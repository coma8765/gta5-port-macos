#pragma once
#include "gpu/commands.hpp"
#include <string>

namespace ps5::gpu {
// Synthetic fixture instructions, with one word per EMIT or SAMPLE.
// EMIT (01, xy mask, u, v) maps a normalized UV corner to clip space.
// SAMPLE (02–04, rgba mask, interpolation, texture slot) follows the gain move.
inline constexpr Word triangle_vertex[]{0x01030000, 0x01030100, 0x01030001};

// Apply to normalized RGB before gain. Alpha passes through unchanged.
enum class ColorOp : Word { identity = 0, swap_rb = 1, invert = 2 };

struct ShaderPair {
    std::array<std::array<float, 4>, 3> vertices; // clip x, clip y, u, v
    float gain;
    ColorOp color_op = ColorOp::identity;
};

// Closed IR for the generated fixture. Each stage has one legal interface.
// Gain and color operation are per-invocation operands in ShaderPair, which
// also remains the packed constant block used by the comparison backend.
struct EmitUV {
    bool u, v;
    bool operator==(const EmitUV&) const = default;
};
struct SampleUV {
    static constexpr Word texture_slot = 0;
    static constexpr Word perspective = 1;
};
struct ScaleRGB {
    SampleUV input;
    float gain;
    ColorOp operation;
    static constexpr Word gain_buffer = 0;
    static constexpr Word operation_buffer = 1;
};
struct ExportRGBA {
    ScaleRGB rgb; // alpha comes from the same sample, unmodified
};
struct PairProgram {
    std::array<EmitUV, 3> vertex;
    ExportRGBA fragment;
};

PairProgram lower_pair(const ShaderPair& pair);
std::string emit_msl(const PairProgram& program);

// Errors use word offsets relative to the offending stage.
ShaderPair translate_pair(std::span<const Word> vertex, std::span<const Word> fragment);
}
