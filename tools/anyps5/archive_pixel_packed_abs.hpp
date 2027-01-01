#pragma once

#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// VOP3 V_CVT_PKRTZ_F16_F32 vD, vLo, |vHi|. Match both register
// selectors and all modifier bits, including the unused third source.
inline bool pixel_packed_abs(const ShaderRecompiler::RdnaInstruction& i) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    return i.op == RdnaOpcode::VCvtPkrtzF16F32 && i.family == RdnaInstructionFamily::VOP3 &&
           i.wordCount == 2 && i.destination.kind == K::VectorRegister &&
           i.source0.kind == K::VectorRegister && i.source1.kind == K::VectorRegister &&
           !i.source0.absolute && !i.source0.negate && i.source1.absolute && !i.source1.negate &&
           i.rawWords[0] == (0xd52f0200u | i.destination.reg) &&
           i.rawWords[1] == (0x20100u | i.source0.reg | (i.source1.reg << 9));
}
}
