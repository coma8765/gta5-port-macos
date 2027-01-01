#pragma once
#include "RdnaDecoder/RdnaProgram.hpp"
#include <bitset>

namespace archive_graphics {
// One straight-line partition of the incoming EXEC. Check both edges even
// when an empty mask will skip operand and resource resolution in one arm.
struct VertexExecPair {
    unsigned complement, restore;
    std::bitset<108> modified, loading;

    static VertexExecPair prove(const ShaderRecompiler::RdnaProgram& program,
                                const ShaderRecompiler::RdnaInstruction& branch,
                                unsigned saved, auto check) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using F = RdnaInstructionFamily;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const auto mid = branch.branchTarget;
        const auto* save = at(branch.programCounter-4);
        const auto* flip = at(mid);
        const auto* skip = at(mid+4);
        check(saved < 106 && save && save->op == SAndSaveexecB64 && save->wordCount == 1 &&
              save->destination.reg == saved && branch.wordCount == 1 &&
              flip && flip->wordCount == 1 && flip->rawWords[0] == (0x8afe7e00u | saved) &&
              skip && skip->op == SCbranchExecz && skip->wordCount == 1);
        const auto end = skip->branchTarget;
        const auto* restore = at(end);
        check(restore && restore->op == SMovB64 && restore->wordCount == 1 &&
              restore->rawWords[0] == (0xbefe0400u | saved));
        auto arm = [&](unsigned pc, unsigned limit) {
            check(pc < limit);
            while (pc < limit) {
                const auto* i = at(pc);
                check(i && i->wordCount && i->unsupportedReason.empty());
                const auto next = pc + 4*i->wordCount;
                check(next > pc && next <= limit);
                // No inner control flow, implicit EXEC updates or vector memory.
                const bool compare = i->family == F::VOPC && (i->op == VCmpGeF32 ||
                    i->op == VCmpNeU32 || i->op == VCmpGeU32);
                const bool vector = (i->family == F::VOP1 || i->family == F::VOP2 ||
                                     i->family == F::VOP3) &&
                                     i->destination.kind == RdnaOperandKind::VectorRegister;
                const bool load = i->op == SBufferLoadDword || i->op == SBufferLoadDwordx2 ||
                    i->op == SBufferLoadDwordx4 || i->op == SBufferLoadDwordx8 ||
                    i->op == SBufferLoadDwordx16;
                check(vector || compare || load || i->op == SMovB32 || i->op == SWaitcnt ||
                      (i->op == SAndB64 && i->destination.kind == RdnaOperandKind::VccLo));
                if (compare || load || i->op == SMovB32) {
                    const unsigned dst = i->destination.reg;
                    const unsigned count = compare ? 2 : load ? i->dataDwordCount : 1;
                    if (i->destination.kind == RdnaOperandKind::ScalarRegister)
                        check(dst+count <= saved || dst >= saved+2);
                }
                pc = next;
            }
        };
        arm(branch.programCounter+4,mid);
        arm(mid+8,end);
        return {mid,end};
    }
};
}
