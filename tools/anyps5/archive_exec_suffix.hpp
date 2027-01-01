#pragma once
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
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
