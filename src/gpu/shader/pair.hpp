#pragma once
#include "gpu/commands.hpp"

namespace ps5::gpu {
// Synthetic fixture instructions, with one word per EMIT or SAMPLE.
// EMIT (01, xy mask, u, v) maps a normalized UV corner to clip space.
// SAMPLE (02, rgba mask, interpolation, texture slot) follows the gain move.
inline constexpr Word triangle_vertex[]{0x01030000, 0x01030100, 0x01030001};

struct ShaderPair {
    std::array<std::array<float, 4>, 3> vertices; // clip x, clip y, u, v
    float gain; // multiply sampled RGB, preserve alpha
};

// Errors use word offsets relative to the offending stage.
ShaderPair translate_pair(std::span<const Word> vertex, std::span<const Word> fragment);
}
