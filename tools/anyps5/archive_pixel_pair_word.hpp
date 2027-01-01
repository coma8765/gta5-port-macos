#pragma once

#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// Called only at a verified post-pair multiply. Neither empty edge
// rejoins the live path. On surviving lanes the scalar comparison sees
// the same word, but this is not proof that any lane survived.
struct PixelPairWord {
    unsigned load{};

    void match(const ShaderRecompiler::RdnaProgram& program, unsigned multiply,
               unsigned pair, const ScalarMemory& sm, std::span<const Read> reads) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const auto* prior = at(pair);
        const auto* move = at(multiply+8);
        const auto* word = at(multiply+12);
        const auto* wait = at(multiply+20);
        const auto* cmp = at(multiply+24);
        if (!prior || !move || move->op != O::VMovB32 || move->wordCount != 1 ||
            move->source0.kind != K::FloatInlineConstant ||
            !PixelReadChoice::direct(word) || word->destination.kind != K::VccLo ||
            word->source1.kind != K::Null || word->source0.reg != prior->source0.reg ||
            !sm.direct(word->source0.reg,4) ||
            !wait || wait->op != O::SWaitcnt || wait->wordCount != 1 ||
            (wait->rawWords[0] & 0x3f00u) ||
            !cmp || cmp->op != O::SCmpLgU32 || cmp->wordCount != 1 ||
            cmp->rawWords[0] != 0xbf076a80u || cmp->source0.kind != K::IntegerInlineConstant ||
            cmp->source0.value || cmp->source1.kind != K::VccLo) return;

        // Only mandatory reads preceding the filters are in the plan.
        // The covered pair did not add a slot or extend this prefix.
        if (std::ranges::any_of(reads,[&](const Read& r) {
                return r.prefix() && r.sgpr == word->source0.reg &&
                       r.offset+r.bytes >= uint64_t(word->memoryOffset)+4;
            })) load = word->programCounter;
    }

    bool contains(unsigned pc, PixelPredicates& pred) {
        if (!load || pc < load) return false;
        if (pc == load || pc == load+8 || pc == load+12) return true;
        // SCC has captured the comparison. No later scalar or vector
        // instruction may consume the conditional VCC_LO definition.
        pred.literals[106].clear();
        load = 0;
        return false;
    }
};
}
