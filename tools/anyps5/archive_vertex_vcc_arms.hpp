#pragma once
#include <bitset>
#include "archive_exec_suffix.hpp"
#include "archive_smem.hpp"
#include "archive_pair_binding.hpp"

namespace archive_graphics {
// The uniform comparison is captured before either its source DWORD or
// its explicit destination pair can be recycled. Only an intact copy to
// VCC can carry this read index to the split.
inline int vertex_neq_read(const ScalarMemory& sm, std::span<const Read> reads, unsigned reg) {
    const auto x = sm.value(reg);
    if (x.terms.size() != 1 || x.terms[0].op != ScalarOffset::loaded || x.terms[0].word) return -1;
    const unsigned n = x.terms[0].value;
    if (n >= reads.size()) return -1;
    const auto& r = reads[n];
    if (r.raw || r.soffset || r.bytes != 4 || r.parent_word || unsigned(r.parent) >= n) return -1;
    const auto& p = reads[r.parent];
    return p.raw && p.parent == -1 && !p.soffset && !p.program && p.bytes == 16 ? int(n) : -1;
}

// Both arms read two identical table entries and three fields through
// the first entry. Only the final x8 displacement depends on the branch.
struct VertexVccArms {
    unsigned first, second, join;
    ScalarOffset selected;
    std::bitset<108> private_words{};

    static std::optional<VertexVccArms> prove(const ShaderRecompiler::RdnaProgram& program,
            const ShaderRecompiler::RdnaInstruction& branch, unsigned test, const ScalarMemory& sm, auto require) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const unsigned first = branch.programCounter+4, second = branch.branchTarget;
        const auto* jump = at(second-4);
        if (!jump || jump->op != SBranch || jump->wordCount != 1 || second < first+56 ||
            jump->branchTarget < second+52 || !at(jump->branchTarget)) return {};
        const unsigned join = jump->branchTarget;
        auto prefix = [&](unsigned pc) {
            const auto* mov = at(pc);
            if (!mov || mov->op != VMovB32 || mov->wordCount != 1 ||
                (mov->rawWords[0] & 0xfe01ffffu) != 0x7e0002f2u) return false;
            for (unsigned delta : {20u,48u}) {
                const auto* wait = at(pc+delta);
                if (!wait || wait->op != SWaitcnt || wait->rawWords[0] != 0xbf8cc07fu) return false;
            }
            unsigned desc = 0;
            for (auto [delta,op] : {std::pair{4u,0xf4080000u}, {12u,0xf4080000u},
                                    {24u,0xf4280000u}, {32u,0xf4240000u}, {40u,0xf42c0000u}}) {
                const auto* i = at(pc+delta);
                if (!i || !i->unsupportedReason.empty() || i->wordCount != 2 || i->family != RdnaInstructionFamily::SMEM ||
                    (i->rawWords[0] & 0xffffe000u) != op || (i->rawWords[1] & 0xfff00003u) != 0xfa000000u ||
                    i->source0.kind != K::ScalarRegister ||
                    i->destination.kind != (delta == 32 ? K::VccLo : K::ScalarRegister)) return false;
                const unsigned base = i->source0.reg;
                if (delta == 4) desc = i->destination.reg;
                if (delta < 20) {
                    if (!sm.direct(base,2) || desc < 8 || desc > 96 || (desc & 3) ||
                        i->destination.reg != desc+(delta-4)/2 || (base < desc+8 && base+2 > desc)) return false;
                } else if (base != desc) return false;
                if (delta == 24) {
                    const unsigned dst = i->destination.reg, pointer = at(pc+4)->source0.reg;
                    if (dst < desc+8 || dst > 100 || (dst & 3) ||
                        (pointer < dst+4 && pointer+2 > dst)) return false;
                }
                if (delta == 40 && i->destination.reg != 0) return false;
            }
            return at(pc+4)->source0.reg == at(pc+12)->source0.reg;
        };
        if (!prefix(first) || !prefix(second) || at(first+4)->source0.reg != at(second+4)->source0.reg)
            return {};
        for (unsigned delta : {4u,12u,24u,32u})
            if (at(first+delta)->rawWords[1] != at(second+delta)->rawWords[1]) return {};

        // No exit may bypass the join. Nested EXEC skips stay within
        // their arm and retain their ordinary save/restore validation.
        for (auto [pc,end] : {std::pair{first+52,second-4}, {second+52,join}}) {
            unsigned restore = 0;
            while (pc < end) {
                const auto* i = at(pc);
                if (!i || !i->wordCount || !i->unsupportedReason.empty()) return {};
                if (i->op == SAndSaveexecB64) {
                    const auto* skip = at(pc+4);
                    if (restore || !skip || skip->op != SCbranchExecz) return {};
                }
                if (i->destination.kind == K::ExecLo) {
                    if (pc != restore) return {};
                    restore = 0;
                }
                if (i->family == RdnaInstructionFamily::SOPP && i->op != SWaitcnt) {
                    if (i->op != SCbranchExecz || i->branchTarget <= pc || i->branchTarget >= end ||
                        !at(i->branchTarget)) return {};
                    const auto* save = at(pc-4);
                    if (!save || save->op != SAndSaveexecB64) return {};
                    const unsigned saved = save->destination.kind == K::VccLo ? 106 : save->destination.reg;
                    restore = exec_restore_pc(program,i->branchTarget,saved,require);
                    if (restore >= end) return {};
                }
                pc += 4*i->wordCount;
            }
            if (pc != end || restore) return {};
        }
        using E = ScalarOffset;
        // NEQ includes unordered. Both signs of zero take VCCZ.
        auto nonzero = E::combine(E::bit_and,{{{E::loaded,test}}},{{{E::literal,0x7fffffffu}}});
        return VertexVccArms{first,second,join,E::three(E::select,nonzero,
            {{{E::literal,at(first+40)->memoryOffset}}},{{{E::literal,at(second+40)->memoryOffset}}})};
    }

    // Both alternatives must reach an X fetch from the same second table
    // entry before changing EXEC or overwriting any scalar word. The
    // converted index and the destination may alias on either edge.
    bool indexed_x(const ShaderRecompiler::RdnaProgram& program,
                   const ShaderRecompiler::RdnaInstruction& load) const {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using F = RdnaInstructionFamily;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        auto fetch = [&](unsigned start, unsigned end) -> const RdnaInstruction* {
            const RdnaInstruction* prev = nullptr;
            for (unsigned pc = start+52; pc < end;) {
                const auto* i = at(pc);
                if (!i || !i->wordCount || !i->unsupportedReason.empty()) return nullptr;
                if (i->op == BufferLoadFormatX) {
                    const auto* wait = at(pc+8);
                    if (!prev || prev->op != VCvtU32F32 || prev->wordCount != 1 ||
                        (prev->rawWords[0] & 0xfe01ff00u) != 0x7e000f00u ||
                        prev->destination.reg != i->source0.reg || pc+12 > end ||
                        i->wordCount != 2 || i->rawWords[0] != 0xe0002000u ||
                        (i->rawWords[1] & 0xffe00000u) != 0x80000000u ||
                        i->source1.reg != at(start+12)->destination.reg ||
                        !wait || wait->rawWords[0] != 0xbf8c3f70u) return nullptr;
                    return i;
                }
                if ((i->family != F::VOP1 && i->family != F::VOP2 && i->family != F::VOP3) ||
                    i->destination.kind != RdnaOperandKind::VectorRegister) return nullptr;
                prev = i;
                pc += 4*i->wordCount;
            }
            return nullptr;
        };
        const auto* left = fetch(first,second-4);
        const auto* right = fetch(second,join);
        return left && right && (&load == left || &load == right);
    }

    bool accepts(unsigned pc) const {
        for (unsigned start : {first,second})
            if (pc >= start+4 && pc < start+52) return true;
        return false;
    }
    void record(Read& r, unsigned dst, unsigned count) {
        for (unsigned n = dst; n < dst+count; ++n) private_words.set(n);
        if (count == 8) {
            r.offset = 0;
            r.soffset = selected;
        }
    }
    void discard(auto save) {
        for (unsigned n = 0; n < private_words.size(); ++n)
            if (private_words[n]) save(n,{});
        private_words.reset();
    }
};

// A varying EXECZ can skip both reads. Borrow only existing unconditional
// bindings, and never publish the temporary descriptor to ScalarMemory.
struct VertexVccReload {
    unsigned dst, descriptor;
    unsigned pair_pc{};
    std::optional<unsigned> payload{};
    unsigned payload_word{};
    bool waiting = true;

    // A standalone varying SAVEEXEC leaves one max(0, VGPR) before the
    // reload. The enclosing guard has already checked the exact restore.
    static bool standalone(const ShaderRecompiler::RdnaProgram& program, unsigned pc, unsigned saved) {
        using namespace ShaderRecompiler;
        if (pc < 12) return false;
        const auto* save = FindInstructionAtProgramCounter(program,pc-12);
        const auto* skip = FindInstructionAtProgramCounter(program,pc-8);
        const auto* max = FindInstructionAtProgramCounter(program,pc-4);
        return save && save->rawWords[0] == (0xbe80246au | (saved << 16)) &&
               skip && skip->op == RdnaOpcode::SCbranchExecz &&
               max && max->op == RdnaOpcode::VMaxF32 && max->wordCount == 1 &&
               (max->rawWords[0] & 511u) == 128;
    }

    static VertexVccReload begin(const ShaderRecompiler::RdnaProgram& program,
            const ShaderRecompiler::RdnaInstruction& i, const std::optional<VertexVccArms>& arms,
            unsigned saved, const ScalarMemory& sm, std::span<const Read> reads,
            std::span<const unsigned> unconditional, auto require) {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        const auto pc = i.programCounter;
        if (arms) {
            require(pc >= 28);
            auto at = [&](unsigned delta) { return FindInstructionAtProgramCounter(program,pc-delta); };
            // The paired proof checks the indexed X and its VM drain. Tie the
            // actual result to the immediately following NLT, SAVEEXEC and EXECZ.
            const auto* x = at(28);
            const auto* cmp = at(16);
            require(x && arms->indexed_x(program,*x) && cmp &&
                    cmp->op == RdnaOpcode::VCmpNltF32 && cmp->source0.reg == x->destination.reg &&
                    at(8) && at(8)->rawWords[0] == (0xbe80246au | (saved << 16)) &&
                    at(4) && at(4)->op == RdnaOpcode::SCbranchExecz);
        } else require(standalone(program,pc,saved));
        const unsigned base = i.source0.reg, dst = i.destination.reg;
        require(i.dataDwordCount == 4 && i.source0.kind == K::ScalarRegister && sm.direct(base,2) &&
                i.destination.kind == K::ScalarRegister && !(dst & 3) && dst <= 100 &&
                (dst+4 <= saved || saved+2 <= dst) && (dst+4 <= base || base+2 <= dst) &&
                i.wordCount == 2 && i.rawWords[0] == (0xf4080000u | dst << 6 | base >> 1) &&
                (i.rawWords[1] & 0xfff00003u) == 0xfa000000u);
        for (unsigned n : unconditional) {
            const auto& r = reads[n];
            if (r.raw && r.parent == -1 && !r.program && !r.soffset && r.sgpr == base-8 &&
                r.offset == i.memoryOffset && r.bytes == 16) return {dst,n};
        }
        throw std::runtime_error("guarded descriptor requires unconditional x4 coverage at byte " +
                                 std::to_string(pc));
    }

    // begin() tied this reload to the retired X, NLT and SAVEEXEC.
    // Check that the entire pair and its drain are still inside that
    // EXECZ arm, on the correct side of the uniform VCCZ split.
    bool linked_scope(const auto& guards) const {
        if (guards.size() == 1) return true;
        if (guards.size() != 2) return false;
        const auto& outer = guards.front();
        const auto& inner = guards.back();
        if (!outer.paired || !outer.mask.uniform || inner.mask.uniform ||
            inner.restore_pc || inner.restore >= 106 || !inner.reload ||
            &*inner.reload != this || pair_pc >= inner.target || inner.target - pair_pc < 12)
            return false;
        const auto& arms = *outer.paired;
        if (outer.alternate_start)
            return outer.alternate_start == arms.second && outer.target == arms.join &&
                   pair_pc > arms.second && inner.target < arms.join;
        return outer.target == arms.second && outer.alternate_end == arms.join &&
               pair_pc > arms.first && inner.target < arms.second - 4;
    }

    void load_pair(const ShaderRecompiler::RdnaInstruction& i, std::span<const Read> reads,
                   std::span<const unsigned> unconditional, const auto& state, const auto& guards, auto require) {
        using K = ShaderRecompiler::RdnaOperandKind;
        require(!waiting && !payload && i.programCounter == pair_pc && i.wordCount == 2 &&
                i.dataDwordCount == 2 && i.destination.kind == K::VccLo &&
                i.source0.kind == K::ScalarRegister && i.source0.reg == dst &&
                i.rawWords[0] == (0xf4241a80u | dst >> 1) &&
                (i.rawWords[1] & 0xfff00003u) == 0xfa000000u);
        for (unsigned n : unconditional) {
            const auto& r = reads[n];
            // An indirect slot starts at the prior read's byte offset. Neither
            // the descriptor itself nor a disjoint read covers a buffer prefix.
            if (r.raw || r.parent != int(descriptor) || r.parent_word || r.soffset ||
                r.bytes < 8 || r.offset > i.memoryOffset) continue;
            const unsigned delta = i.memoryOffset - r.offset;
            if (delta > r.bytes-8 || (delta & 3)) continue;
            payload = n;
            payload_word = delta/4;
            waiting = true;
            return;
        }
        if (state.linked_pairs() && linked_scope(guards)) {
            state.check_pair_program();
            const auto pair = bind_guarded_pair(state,reads,unconditional,descriptor,i.memoryOffset);
            payload = pair.read;
            payload_word = pair.word;
            waiting = true;
            return;
        }
        throw std::runtime_error("guarded VCC payload requires unconditional x2 coverage at byte " +
                                 std::to_string(i.programCounter));
    }
};
}
