#pragma once

#include "gpu/indexed_queue.hpp"

namespace ps5::gpu {
struct GraphicsUsers {
    Word first_sgpr;
    std::vector<Word> words;
};

namespace graphics_user_detail {
// AnyPS5 7251c7a8 DrawDecode.cpp ReadUserWords and DecodeGraphicsPrograms.
// Only the count high bit belongs to bit 27. Bits 28..31 request shared VGPRs.
inline Word count(const std::shared_ptr<const RegisterFile>& state, std::size_t at, Word offset) {
    const Word reg = 0x2c00 + offset;
    const auto value = register_value(state, reg);
    if (!value) throw Error{"missing_stage_user_count", at, reg};
    const Word n = ((*value >> 1) & 31) | (((*value >> 27) & 1) << 5);
    if (n > 32) throw Error{"stage_user_count_overflow", at, reg};
    if (*value >> 28) throw Error{"shared_vgpr_not_supported", at, reg};
    return n;
}

inline std::vector<Word> read(const std::shared_ptr<const RegisterFile>& state,
                              std::size_t at, Word base, Word n) {
    if (n > 32) throw Error{"stage_user_count_overflow", at, 0x2c00 + base};
    std::vector<Word> words;
    words.reserve(n);
    for (Word i = 0; i < n; ++i) {
        const Word reg = 0x2c00 + base + i;
        const auto value = register_value(state, reg);
        if (!value) throw Error{"missing_stage_user_word", at, reg};
        words.push_back(*value);
    }
    return words;
}
}

// Nonlegacy primitive and fragment stages only. first_sgpr is the shader
// register receiving words[0], not padding in the captured SH user bank.
inline GraphicsUsers graphics_users(const IndexedDrawStep& draw, bool primitive) {
    const Word resources = primitive ? 0x8b : 0x0b;
    const auto at = draw.indices.draw_offset;
    const Word count = graphics_user_detail::count(draw.registers, at, resources);
    return {primitive ? 8u : 0u, graphics_user_detail::read(draw.registers, at, resources + 1, count)};
}
}
