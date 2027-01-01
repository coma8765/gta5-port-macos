#pragma once
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// Separate V_MAC_F32 with an implicit old VDST. Require zero in the
// unused SRC2 field and allow only the post-add x2 output modifier.
inline bool vertex_scaled_mac(const ShaderRecompiler::RdnaInstruction& i) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    const auto &a = i.source0, &b = i.source1, &d = i.destination;
    return i.family == RdnaInstructionFamily::VOP3 && i.op == RdnaOpcode::VMacF32 &&
           i.opcodeId == 0x11f && i.wordCount == 2 && i.sourceCount == 2 &&
           d.kind == K::VectorRegister && d.omod == 1 &&
           a.kind == K::VectorRegister && b.kind == K::VectorRegister &&
           i.rawWords[0] == (0xd51f0000u | d.reg) &&
           i.rawWords[1] == ((1u << 27) | (256u + a.reg) | ((256u + b.reg) << 9));
}
}
