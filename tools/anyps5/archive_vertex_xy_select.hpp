#pragma once
#include "archive_smem.hpp"

namespace archive_graphics {
// The in-place s27 select needs its comparison expression at bind time.
// Only the intervening plain vector minimum writes a result (v27, not
// s27). Neither it nor the following maximum changes SCC or the view.
inline bool vertex_xy_select_gap(const ShaderRecompiler::RdnaProgram& program,
                                 const ShaderRecompiler::RdnaInstruction& i,
                                 const ScalarOffset& comparison, const ScalarMemory& sm) {
    using namespace ShaderRecompiler;
    using enum RdnaOpcode;
    using F = RdnaInstructionFamily;
    if (i.op != VMinF32 || i.family != F::VOP2 || i.wordCount != 1 ||
        i.rawWords[0] != 0x1e36080eu || !comparison || i.programCounter < 4) return false;
    auto at = [&](unsigned pc, RdnaOpcode op, unsigned word) {
        const auto* p = FindInstructionAtProgramCounter(program,pc);
        return p && p->op == op && p->wordCount == 1 && p->rawWords[0] == word;
    };
    const unsigned pc = i.programCounter;
    const auto* xy = FindInstructionAtProgramCounter(program,pc+12);
    if (!at(pc-4,SCmpEqU32,0xbf068030u) || !at(pc+4,SCselectB32,0x851b6a1bu) ||
        !at(pc+8,VMaxF32,0x20380af2u) || !xy || xy->op != BufferLoadFormatXy ||
        xy->family != F::MUBUF || xy->wordCount != 2 || xy->rawWords[0] != 0xe0042000u ||
        xy->rawWords[1] != 0x34060408u) return false;
    // Preserve the exact live condition only. The normal select still
    // requires both arms and composed() checks all four descriptor words.
    using E = ScalarOffset;
    return comparison == E::combine(E::equal,sm.value(48),{{{E::literal,0}}});
}
}
