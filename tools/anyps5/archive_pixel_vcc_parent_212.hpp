#pragma once

#include "archive_pixel_vcc_descriptor_72.hpp"

namespace archive_graphics {
// Either inner EXECZ can skip the entire descriptor chain. Only a
// separate, unconditional raw read after the VCC join can own this quad.
// Keep the obligation outside PixelVccDescriptor72, which ends at the join.
struct PixelVccParent212 {
    unsigned owner{}, base{}, offset{}, slot{};

    static bool raw(const ShaderRecompiler::RdnaInstruction& i) {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        return i.op == RdnaOpcode::SLoadDwordx4 && i.family == RdnaInstructionFamily::SMEM &&
               i.wordCount == 2 && i.dataDwordCount == 4 && i.unsupportedReason.empty() &&
               i.source0.kind == K::ScalarRegister && i.destination.kind == K::ScalarRegister &&
               i.source1.kind == K::Null && (i.rawWords[1] >> 25) == 125 &&
               !(i.rawWords[0] & 0x3e000u) && !(i.rawWords[1] & 0x1e00003u);
    }

    static unsigned common(const ShaderRecompiler::RdnaProgram& program,
                           const ShaderRecompiler::RdnaInstruction& load, unsigned join) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using F = RdnaInstructionFamily;
        using K = RdnaOperandKind;
        const unsigned ptr = load.source0.reg;
        unsigned frontier = join;
        for (const auto& op : program.instructions) {
            const auto pc = op.programCounter;
            if (pc <= load.programCounter) continue;
            if (!op.wordCount || !op.unsupportedReason.empty()) return 0;
            // A same-offset read inside a forward SCC skip is not an owner.
            if (op.family == F::SOPP && op.op != O::SWaitcnt) {
                if ((op.op != O::SCbranchExecz && op.op != O::SCbranchScc0 && op.op != O::SBranch) ||
                    op.branchTarget <= pc) return 0;
                frontier = std::max(frontier,op.branchTarget);
            }
            if (pc >= frontier && raw(op) && op.source0.reg == ptr && op.memoryOffset == load.memoryOffset) {
                // The common drain may follow independent interpolation.
                for (unsigned p = pc+8; const auto* next = FindInstructionAtProgramCounter(program,p); p += 4) {
                    if (next->wordCount != 1 || !next->unsupportedReason.empty()) return 0;
                    if (next->op == O::SWaitcnt) return next->rawWords[0] == 0xbf8cc07fu ? pc : 0;
                    if (next->op != O::VInterpP2F32) return 0;
                }
                return 0;
            }
            if (op.destination2.kind == K::ScalarRegister) return 0;
            if (op.destination.kind == K::ScalarRegister) {
                const unsigned width = op.family == F::SMEM ? op.dataDwordCount : op.is64Bit ? 2 : 1;
                const unsigned dst = op.destination.reg;
                if (!width || (dst < ptr+2 && ptr < dst+width)) return 0;
            }
        }
        return 0;
    }

    bool issue(const ShaderRecompiler::RdnaProgram& program, const ShaderRecompiler::RdnaInstruction& i,
               const PixelVccDescriptor72& vcc, PixelPredicates& pred, ScalarMemory& sm,
               PixelStageBuilder& stage, std::string& args, auto require) {
        using O = ShaderRecompiler::RdnaOpcode;
        if (!vcc.join || !vcc.formatted.left || pred.regions.size() != 2 || !raw(i) ||
            pred.activity() != PixelPredicates::Activity::unresolved || sm.pending_words().any() ||
            !sm.direct(i.source0.reg,2)) return false;
        auto& inner = pred.regions.back();
        const bool second = pred.regions.front().alternate;
        const unsigned pc = i.programCounter, dst = i.destination.reg;
        if (inner.start != (second ? vcc.formatted.right : vcc.formatted.left)+20 ||
            pc != inner.start+8 || inner.local_reload != pred.none || inner.written.any() ||
            pc+12 > inner.target || second != bool(owner)) return false;
        auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
        for (bool alternate : {false,true}) {
            const auto p = (alternate ? vcc.formatted.right : vcc.formatted.left)+28;
            const auto* parent = at(alternate ? vcc.other : vcc.first);
            const auto* edge = at(p-4);
            const auto* nested = at(p);
            const auto* wait = at(p+8);
            if (!parent || !edge || edge->op != O::SCbranchExecz || edge->branchTarget < p+12 ||
                !nested || !raw(*nested) || nested->rawWords[0] != parent->rawWords[0] ||
                nested->destination.reg != parent->destination.reg ||
                nested->rawWords[1] != i.rawWords[1] || nested->source0.reg != i.source0.reg ||
                nested->memoryOffset != i.memoryOffset || !wait || wait->op != O::SWaitcnt ||
                wait->wordCount != 1 || !wait->unsupportedReason.empty() ||
                wait->rawWords[0] != 0xbf8cc07fu) return false;
        }
        if (!second) {
            owner = common(program,i,vcc.join);
            if (!owner) return false;
            base = i.source0.reg;
            offset = i.memoryOffset;
        }
        scalar_load(sm,stage.reads,args,i,dst);
        const auto& r = stage.reads.back();
        if (!second) slot = r.slot;
        require(same(r));
        for (unsigned n = 0; n < 4; ++n) pred.overwrite(dst+n,require);
        inner.local_reload = dst; // ordinary EXEC restore invalidates the entire quad
        return true;
    }

    bool same(const Read& r) const {
        return r.raw && r.parent == -1 && !r.parent_word && !r.program && !r.soffset &&
               r.bytes == 16 && r.sgpr == base && r.offset == offset && r.slot == slot;
    }

    void commit(unsigned pc, const Read& r, const PixelPredicates& pred, auto require) {
        if (!owner || pc != owner) return;
        require(!pred.guarded() && same(r));
        owner = 0;
    }
};
}
