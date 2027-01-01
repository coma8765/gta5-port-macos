#pragma once

#include "archive_pixel_pair_word.hpp"

namespace archive_graphics {
// The two SCC0 exits terminate without a live export. Only the exact
// surviving lanes observe this product. It neither consumes nor proves
// the SCC decision from the intervening scalar comparison.
inline bool pixel_second_multiply(const ShaderRecompiler::RdnaProgram& program,
                                  const PixelPairWord& word,
                                  const ShaderRecompiler::RdnaInstruction& i) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    if (word.load < 28 || i.programCounter != word.load+16 ||
        i.op != RdnaOpcode::VMulF32 || i.family != RdnaInstructionFamily::VOP2 ||
        i.wordCount != 1 || i.destination.kind != K::VectorRegister ||
        i.source0.kind != K::VectorRegister || i.source1.kind != K::VectorRegister)
        return false;
    const unsigned lo = i.source0.reg, hi = i.source1.reg;
    if (lo == hi || lo >= 256 || hi >= 256 || i.destination.reg != lo ||
        i.rawWords[0] != (0x10000100u | (lo << 17) | (hi << 9) | lo)) return false;

    // PixelPairWord is armed only after the checked pair and scale.
    // The two products must still own the sources after the scale and
    // move. The word, wait and compare write no VGPRs. Normal VOP2
    // lowering checks readiness and captures both inputs before writing.
    auto writer = [&](unsigned distance) {
        return FindInstructionAtProgramCounter(program,word.load-distance);
    };
    const auto* low = writer(28);
    const auto* high = writer(20);
    if (!low || !high || low->destination.reg != lo || high->destination.reg != hi) return false;
    for (unsigned distance : {12u,4u}) {
        const auto* op = writer(distance);
        if (!op || op->destination.reg == lo || op->destination.reg == hi) return false;
    }
    return true;
}
}
