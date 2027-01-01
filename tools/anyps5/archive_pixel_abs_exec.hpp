#pragma once

#include "archive_pixel_coverage.hpp"

namespace archive_graphics {
// Entry EXEC is saved before a DWORD SDWA compare. The EXECZ bypass
// restores that exact pair. The live arm can remove only its own lanes
// with a fresh VCC comparison immediately before the common restore.
struct PixelAbsExec {
    unsigned filter{};
    PixelCoverage exit;

    static bool encoding(const ShaderRecompiler::RdnaInstruction& i) {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        return i.op == RdnaOpcode::VCmpxGtF32 && i.family == RdnaInstructionFamily::VOPC &&
               i.opcodeId == 0x14 && i.wordCount == 2 && i.rawWords[0] == 0x7c28d4f9u &&
               i.rawWords[1] == (0x86260000u | i.source0.reg) &&
               i.destination.kind == K::ExecLo && i.source0.kind == K::VectorRegister &&
               i.source0.absolute && !i.source0.negate && i.source1.kind == K::VccLo;
    }

    unsigned validate(const ShaderRecompiler::RdnaProgram& program,
                      const ShaderRecompiler::RdnaInstruction& i,
                      const PixelPredicates& pred, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const unsigned pc = i.programCounter;
        require(pc >= 20 && pred.saved < 106 && !pred.guarded() && pred.copies.empty());
        const auto* scalar = at(pc-20);
        const auto* first = at(pc-12);
        const auto* interp = at(pc-8);
        const auto* save = at(pc-4);
        require(scalar && scalar->rawWords[0] == 0xbeea03ffu && scalar->wordCount == 2 &&
                !pred.literals[106].empty() && first && first->op == O::VInterpP1F32 &&
                first->destination.reg == i.source0.reg && interp && interp->op == O::VInterpP2F32 &&
                interp->destination.reg == i.source0.reg && save &&
                save->rawWords[0] == (0xbe80047eu | (pred.saved << 16)));
        const auto* branch = at(pc+8);
        require(branch && branch->op == O::SCbranchExecz && branch->wordCount == 1 &&
                branch->unsupportedReason.empty() && branch->branchTarget >= pc+24);
        filter = branch->branchTarget-8;
        // No wave votes, derivative/helper operations, memory or side
        // effects. Normal lowering checks every operand and protected pair.
        for (unsigned pos = pc+12; pos < filter;) {
            const auto* op = at(pos);
            require(op && op->wordCount && !op->source0.dpp && !op->source0.dpp8);
            switch (op->op) {
            case O::VFloorF32: case O::VAddF32: case O::VMulF32: case O::VMadmkF32:
            case O::VCosF32: case O::VFractF32: case O::VCndmaskB32:
            case O::VCmpGtF32: case O::VCmpLtF32: break;
            case O::SMovB32: require(op->rawWords[0] == 0xbeea03ffu); break;
            default: require(false);
            }
            pos += 4*op->wordCount;
        }
        const auto* last = at(filter-4);
        const auto* remove = at(filter);
        require(last && last->op == O::VCmpGtF32 && last->wordCount == 1 &&
                last->destination.kind == K::VccLo && remove && remove->source1.kind == K::VccLo &&
                exit.match(program,*remove,pred,false));
        exit.arm_filter = true; // check the outer restore after the guarded writes join
        return branch->branchTarget;
    }
};
}
