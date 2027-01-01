#pragma once
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// A VCCZ fallthrough may end with a jump over the alternate arm.
// Accept a chain in the alternate only when every exit has the same
// join. Check instruction boundaries before emitting either side.
inline unsigned vcc_forward_join(const ShaderRecompiler::RdnaProgram& program,
                                 const ShaderRecompiler::RdnaInstruction& branch, auto require) {
    using namespace ShaderRecompiler;
    using enum RdnaOpcode;
    auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
    const auto* jump = at(branch.branchTarget-4);
    if (!jump || jump->op != SBranch) return 0;
    const auto join = jump->branchTarget;
    require(join > branch.branchTarget && at(join));
    unsigned boundary = branch.branchTarget-4;
    require(boundary > branch.programCounter+4);
    for (auto pc = branch.programCounter+4; pc < join;) {
        const auto* i = at(pc);
        require(i && i->wordCount && i->unsupportedReason.empty());
        const auto next = pc + 4*i->wordCount;
        require(next > pc && next <= join);
        if (pc == boundary) {
            require(i->op == SBranch && i->wordCount == 1 && i->branchTarget == join);
            boundary = join;
        } else if (i->op == SCbranchVccz) {
            require(boundary == join && i->wordCount == 1 && i->branchTarget > next &&
                    i->branchTarget <= join && at(i->branchTarget));
            if (i->branchTarget != join) {
                boundary = i->branchTarget-4;
                require(boundary > next);
            }
        } else {
            // Leave EXEC regions to their existing validation. No
            // alternate is authorized, so a later SBranch still fails.
            if (i->op == SAndSaveexecB64 || i->op == SCbranchExecz ||
                i->destination.kind == RdnaOperandKind::ExecLo) return 0;
            require(next <= boundary && (i->family != RdnaInstructionFamily::SOPP || i->op == SWaitcnt));
        }
        pc = next;
    }
    require(boundary == join);
    return join;
}

// Both arms reach the branch target. Moving the VGPR join to that target
// is safe only if the remaining common instructions neither observe EXEC
// nor overwrite the saved pair. Scalar effects still execute exactly once.
inline unsigned exec_restore_pc(const ShaderRecompiler::RdnaProgram& program,
                                unsigned target, unsigned saved, auto require) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    for (;;) {
        const auto* i = FindInstructionAtProgramCounter(program,target);
        require(i && i->wordCount && i->unsupportedReason.empty());
        if (i->op == RdnaOpcode::SMovB64 && i->wordCount == 1 &&
            i->rawWords[0] == (0xbefe0400u | saved)) return target;
        const bool load = i->family == RdnaInstructionFamily::SMEM;
        const auto src = i->source0.kind;
        require(load || (i->op == RdnaOpcode::SMovB32 &&
                         (src == K::IntegerInlineConstant || src == K::FloatInlineConstant ||
                          src == K::LiteralConstant)));
        const auto count = load ? i->dataDwordCount : 1u;
        const auto& d = i->destination;
        require(count && d.kind == K::ScalarRegister && (d.reg+count <= saved || d.reg >= saved+2));
        const auto next = target + 4*i->wordCount;
        require(next > target);
        target = next;
    }
}
}
