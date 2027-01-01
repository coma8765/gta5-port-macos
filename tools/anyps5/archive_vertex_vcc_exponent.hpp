#pragma once
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// Only the inline binary32 exponent mask in the common parameter suffix.
// This defines scalar VCC_LO data, never a wave predicate. The ordinary
// scalar save checks pending writes and invalidates the old pair.
inline bool vertex_vcc_exponent(const ShaderRecompiler::RdnaInstruction& i) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    return i.op == RdnaOpcode::SBfmB32 && i.family == RdnaInstructionFamily::SOP2 &&
           i.wordCount == 1 && i.sourceCount == 2 && i.destination.kind == K::VccLo &&
           i.source0.kind == K::IntegerInlineConstant && i.source0.value == 8 &&
           i.source1.kind == K::IntegerInlineConstant && i.source1.value == 23 &&
           i.rawWords[0] == 0x926a9788u;
}
}
