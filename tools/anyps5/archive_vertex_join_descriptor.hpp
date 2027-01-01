#pragma once
#include "archive_vertex_vcc_arms.hpp"

namespace archive_graphics {
// A future binding is not a reaching SGPR definition. Only the private
// reload may reference it, after its own wait and until its own restore.
struct VertexJoinDescriptor {
    using I = ShaderRecompiler::RdnaInstruction;
    static constexpr unsigned deferred = ~0u;
    unsigned join{}, issue{}, drain{}, root{}, offset{}, destination{};
    std::optional<unsigned> read;
    bool retired = false;

    static bool exact(const Read& r, unsigned root, unsigned offset) {
        return r.raw && r.parent == -1 && !r.parent_word && !r.program && !r.soffset &&
               r.sgpr == root && r.offset == offset && r.bytes == 16;
    }

    // VertexVccArms has checked both forward-only arms, EXEC restores
    // and the jump to the common join. Reject even possible pointer writes
    // in either arm. Beyond the join allow a forward SCC skip, but do not
    // credit any read inside its optional body.
    bool find(const ShaderRecompiler::RdnaProgram& program, const VertexVccArms& arms,
              const I& load) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        const unsigned base = load.source0.reg;
        unsigned mandatory = arms.join, candidate = 0, dst = 0;
        bool pending = false;
        for (unsigned pc = arms.first; ; ) {
            const auto* i = FindInstructionAtProgramCounter(program,pc);
            if (!i || !i->unsupportedReason.empty() || !i->wordCount) return false;
            const auto next = pc + i->wordCount*4;
            if (next <= pc) return false;
            // No pending read may cross into the common suffix from
            // just one side of the SCC split.
            if (pc == mandatory && pending) return false;
            const auto d = i->destination;
            if (i->destination2.kind == K::ScalarRegister) return false;
            if (d.kind == K::ScalarRegister) {
                const unsigned width = i->family == F::SMEM ? i->dataDwordCount : 2;
                if (!width || (d.reg < base+2 && d.reg+width > base)) return false;
            }
            if (pc < arms.join) {
                if (i->family != F::SMEM && i->family != F::SOPP &&
                    i->op != SAndSaveexecB64 && i->op != SMovB64 &&
                    d.kind != K::VectorRegister &&
                    !(d.kind == K::VccLo && (i->family == F::VOPC || i->family == F::VOP3)))
                    return false;
            } else if (i->op == SWaitcnt) {
                if (i->wordCount != 1 || i->rawWords[0] != 0xbf8cc07fu) return false;
                pending = false;
                if (candidate) {
                    join = arms.join;
                    destination = dst;
                    issue = candidate;
                    drain = pc;
                    root = base-8;
                    offset = load.memoryOffset;
                    return true;
                }
            } else if (i->family == F::SMEM) {
                if (candidate && (i->op != SLoadDwordx4 || i->wordCount != 2 ||
                    i->dataDwordCount != 4 || d.kind != K::ScalarRegister ||
                    (d.reg < dst+4 && d.reg+4 > dst))) return false;
                if (i->op == SLoadDwordx4 && pc >= mandatory && !candidate &&
                    i->wordCount == 2 && i->dataDwordCount == 4 &&
                    d.kind == K::ScalarRegister && !(d.reg%4) && d.reg <= 100 &&
                    i->rawWords[0] == (0xf4080000u | d.reg << 6 | base >> 1) &&
                    i->rawWords[1] == load.rawWords[1]) {
                    if (pending) return false;
                    candidate = pc;
                    dst = d.reg;
                }
                pending = true;
            } else if (i->op == SCbranchScc0 && !candidate && !pending && pc >= mandatory) {
                if (i->branchTarget <= pc || !FindInstructionAtProgramCounter(program,i->branchTarget))
                    return false;
                mandatory = i->branchTarget;
            } else if (candidate || (i->op != SCmpGtU32 &&
                       !((i->family == F::VOP1 || i->family == F::VOP2 || i->family == F::VOP3) &&
                         d.kind == K::VectorRegister))) return false;
            pc = next;
        }
    }

    VertexVccReload begin(const ShaderRecompiler::RdnaProgram& program, const I& i,
            const auto& guards, const ScalarMemory& sm,
            std::span<const Read> reads, std::span<const unsigned> prior, auto check) {
        const auto& outer = guards.front();
        const auto& inner = guards.back();
        const auto& arms = outer.paired;
        const unsigned saved = inner.restore, base = i.source0.reg;
        if (!arms || !sm.direct(base,2) ||
            std::ranges::any_of(prior,[&](unsigned n) { return exact(reads[n],base-8,i.memoryOffset); }) ||
            (issue && (base-8 != root || i.memoryOffset != offset || join != arms->join || read || retired)) ||
            (!issue && !find(program,*arms,i)))
            return VertexVccReload::begin(program,i,arms,saved,sm,reads,prior,check);

        const bool right = outer.alternate_start != 0;
        const unsigned end = right ? arms->join : arms->second-4;
        check(guards.size() == 2 && outer.mask.uniform && !inner.mask.uniform &&
              !inner.restore_pc && inner.target < end && inner.target >= i.programCounter+12 &&
              (right ? outer.alternate_start == arms->second && outer.target == arms->join &&
                       i.programCounter > arms->second
                     : outer.target == arms->second && outer.alternate_end == arms->join &&
                       i.programCounter > arms->first));

        // Reuse all the indexed X, NLT, SAVEEXEC and raw encoding checks.
        // This local description never enters the stage or its prior list.
        const Read future[]{ {root,offset,16,true} };
        const unsigned index[]{0};
        auto reload = VertexVccReload::begin(program,i,arms,saved,sm,future,index,check);
        reload.descriptor = deferred;
        return reload;
    }

    // The deferred marker is never a stage read or a payload parent.
    static std::string buffer(const VertexVccReload& reload, std::span<const Read> reads, auto check) {
        if (reload.descriptor == deferred) {
            check(!reload.payload && !reload.payload_word);
            return "joined_descriptor";
        }
        const unsigned n = reload.payload.value_or(reload.descriptor);
        check(n < reads.size());
        return "b" + std::to_string(reads[n].slot);
    }

    void observe(unsigned pc, const ScalarMemory& sm, std::span<const Read> reads, auto check) {
        if (!issue || pc != issue) return;
        check(!read && sm.direct(root+8,2) && !reads.empty() && exact(reads.back(),root,offset));
        auto pending = sm.pending_words();
        for (unsigned j = 0; j < 4; ++j) {
            check(pending[destination+j]);
            pending.reset(destination+j);
        }
        check(pending.none());
        read = unsigned(reads.size()-1);
    }

    void wait(unsigned pc, ScalarMemory& sm, std::span<const Read> reads, std::string& msl, auto check) {
        if (!issue || pc != drain) return;
        check(read && !retired && sm.direct(root+8,2) && *read < reads.size());
        // reference checks all four retired definitions, including word order.
        const auto ref = sm.reference(destination,4);
        check(ref.load == int(*read) && !ref.word && exact(reads[*read],root,offset));
        msl.insert(0,"    const device uint* joined_descriptor = b" +
                     std::to_string(reads[*read].slot) + ";\n");
        retired = true;
    }
};
}
