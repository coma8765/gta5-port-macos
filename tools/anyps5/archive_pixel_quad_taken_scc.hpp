#pragma once

#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// An SCC0 target after a forward S_BRANCH begins the second arm. The
// jump selects the join. Remember the reaching uniform comparison before the first arm
// can replace VCC. Its own mandatory load must already cover the quad.
struct PixelQuadTakenScc {
    unsigned target{}, join{}, owner{};
    std::string bit;

    void branch(const ShaderRecompiler::RdnaProgram& program,
                const ShaderRecompiler::RdnaInstruction& edge, const std::string& condition,
                const ScalarOffset& source) {
        using namespace ShaderRecompiler;
        using F = RdnaInstructionFamily;
        using K = RdnaOperandKind;
        target = 0;
        if (edge.wordCount != 1 || source.terms.size() != 1 || source.terms.front().op != ScalarOffset::loaded ||
            source.terms.front().word || edge.branchTarget <= edge.programCounter+8) return;
        const auto* jump = FindInstructionAtProgramCounter(program,edge.branchTarget-4);
        if (!jump || jump->op != RdnaOpcode::SBranch || jump->wordCount != 1 ||
            jump->branchTarget != edge.branchTarget+32) return;
        // Both paths inherit the same EXEC and queues. Only vector ALU
        // and mask definitions can precede the skip over the taken arm.
        for (unsigned pc = edge.programCounter+4; pc < edge.branchTarget-4;) {
            const auto* i = FindInstructionAtProgramCounter(program,pc);
            if (!i || !i->wordCount || pc+4*i->wordCount > edge.branchTarget-4) return;
            if (i->family != F::VOP1 && i->family != F::VOP2 && i->family != F::VOP3 &&
                i->family != F::VOPC && i->op != RdnaOpcode::SMovB32) return;
            if (i->destination.kind != K::VectorRegister && i->destination.kind != K::VccLo &&
                !(i->family == F::VOPC && i->destination.kind == K::ScalarRegister))
                return;
            pc += 4*i->wordCount;
        }
        target = edge.branchTarget;
        join = jump->branchTarget;
        owner = source.terms.front().value;
        bit = condition;
    }

    bool matches(const ShaderRecompiler::RdnaProgram& program,
                 const ShaderRecompiler::RdnaInstruction& load, const PixelPredicates& pred,
                 const ScalarMemory& sm, const PixelStageBuilder& stage) const {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        if (!target || load.programCounter != target || pred.regions.size() != 1 ||
            owner >= stage.reads.size() || sm.pending_words().any()) return false;
        const auto& arm = pred.regions.front();
        const auto& control = stage.reads[owner];
        if (!arm.alternate || arm.start+4 != target || arm.target != join ||
            arm.restore != pred.none || arm.entry_scc != bit || pred.scc != bit || arm.condition != pred.invert(bit) ||
            load.op != O::SBufferLoadDwordx4 || load.wordCount != 2 || load.dataDwordCount != 4 ||
            load.source0.kind != K::ScalarRegister || load.destination.kind != K::ScalarRegister ||
            load.source1.kind != K::Null || (load.rawWords[1] >> 25) != 125 ||
            !control.prefix() || control.bytes != 4 || control.sgpr != load.source0.reg ||
            !sm.direct(control.sgpr,4) || uint64_t(load.memoryOffset)+16 > uint64_t(control.offset)+4)
            return false;

        // An isolated drain, then three lane-local operations consuming
        // all four words before the join. Normal operand checks still apply.
        auto at = [&](unsigned delta) { return FindInstructionAtProgramCounter(program,target+delta); };
        const auto* wait = at(8);
        const auto* a = at(12);
        const auto* b = at(20);
        const auto* c = at(24);
        const unsigned dst = load.destination.reg;
        auto scalar = [&](const RdnaOperand& op, unsigned n) {
            return op.kind == K::ScalarRegister && op.reg == dst+n;
        };
        return wait && wait->op == O::SWaitcnt && wait->rawWords[0] == 0xbf8cc07fu &&
               a && a->op == O::VMadF32 && a->wordCount == 2 && scalar(a->source1,0) &&
               scalar(a->source2,3) && a->source0.kind == K::VectorRegister &&
               b && b->op == O::VMacF32 && b->wordCount == 1 && scalar(b->source0,1) &&
               b->destination.reg == a->destination.reg &&
               c && c->op == O::VMadF32 && c->wordCount == 2 && scalar(c->source0,2) &&
               c->source1.kind == K::VectorRegister && c->source2.kind == K::VectorRegister &&
               c->source2.reg == b->destination.reg;
    }
};
}
