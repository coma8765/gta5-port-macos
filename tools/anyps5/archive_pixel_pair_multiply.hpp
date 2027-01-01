#pragma once

#include "archive_pixel_dual_scc_pair.hpp"

namespace archive_graphics {
// Both empty edges terminate. Only surviving lanes observe this full
// VGPR replacement, even when the old destination fed the high-half
// multiply. Leave VCC retirement and ordinary ALU emission unchanged.
inline bool pixel_pair_multiply(const PixelDualSccPair& pair,
                                const ShaderRecompiler::RdnaInstruction& i,
                                const PixelPredicates& pred, const ScalarMemory& sm,
                                std::span<const Read> reads) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    if (!pair.start || i.programCounter != pair.start+28 || pred.guarded() ||
        i.op != RdnaOpcode::VMulF32 || i.family != RdnaInstructionFamily::VOP2 ||
        i.wordCount != 2 || i.destination.kind != K::VectorRegister ||
        i.source0.kind != K::FloatInlineConstant || i.source0.value != 0x3f000000u ||
        i.source1.kind != K::ScalarRegister || i.source1.reg >= 106) return false;

    // SDWA DWORD destination and sources, scalar SRC1, no scale, clamp,
    // sign or absolute modifiers. Check the variable fields against decode.
    const unsigned reg = i.source1.reg;
    if (i.rawWords[0] != (0x100000f9u | (i.destination.reg << 17) | (reg << 9)) ||
        i.rawWords[1] != 0x868606f0u || !i.destination.explicitSdwaDst ||
        i.destination.clamp || i.destination.omod || i.source0.negate || i.source0.absolute ||
        i.source1.negate || i.source1.absolute || !pred.literals[reg].empty()) return false;

    // value() checks readiness. Follow the reaching request, including
    // its dynamic offset, rather than treating the SGPR as a user word.
    const auto source = sm.value(reg);
    if (source.terms.size() != 1) return false;
    const auto [op,index,word] = source.terms.front();
    return op == ScalarOffset::loaded && word == 3 && index < reads.size() &&
           !reads[index].raw && reads[index].bytes == 16;
}
}
