#pragma once

#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// One plain VGPR conversion can separate a local descriptor reload from
// its drain. It cannot consume the scalar result, change EXEC or retire
// any queue. The ordinary vector path still checks the operands and join.
inline const ShaderRecompiler::RdnaInstruction* pixel_exec_descriptor_wait(
    const ShaderRecompiler::RdnaProgram& program, unsigned pc) {
    using namespace ShaderRecompiler;
    const auto* next = FindInstructionAtProgramCounter(program,pc);
    if (next && next->op == RdnaOpcode::VCvtU32F32 &&
        next->family == RdnaInstructionFamily::VOP1 && next->wordCount == 1 &&
        next->source0.kind == RdnaOperandKind::VectorRegister &&
        next->destination.kind == RdnaOperandKind::VectorRegister &&
        next->rawWords[0] == (0x7e000f00u | (next->destination.reg << 17) | next->source0.reg))
        return FindInstructionAtProgramCounter(program,pc+4);
    return next;
}
}
