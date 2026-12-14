#include "gpu/shader/pair.hpp"

#include <cmath>

namespace ps5::gpu {
namespace {
EmitUV decode_emit(Word word, std::size_t offset) {
    if ((word >> 24) != 1) throw Error{"unsupported_vertex_opcode", offset};
    if (((word >> 16) & 255) != 3) throw Error{"unsupported_vertex_mask", offset};
    const auto u = (word >> 8) & 255;
    const auto v = word & 255;
    if (u > 1 || v > 1) throw Error{"unsupported_vertex_uv", offset};
    return {bool(u), bool(v)};
}

ScaleRGB decode_sample(std::span<const Word> code) try {
    const auto gain = fragment_gain(code.size() < 2 ? code : code.first(2));
    if (code.size() == 2) throw Error{"truncated_shader", 2};
    const auto word = code[2];
    ColorOp op;
    switch (word >> 24) {
    case 2: op = ColorOp::identity; break;
    case 3: op = ColorOp::swap_rb; break;
    case 4: op = ColorOp::invert; break;
    default: throw Error{"unsupported_fragment_opcode", 2};
    }
    if (((word >> 16) & 255) != 15) throw Error{"unsupported_fragment_mask", 2};
    if (((word >> 8) & 255) != SampleUV::perspective) throw Error{"unsupported_interpolation", 2};
    if ((word & 255) != SampleUV::texture_slot) throw Error{"unsupported_texture_slot", 2};
    if (code.size() > 3) throw Error{"unsupported_shader", 3};
    return {{}, gain, op};
} catch (Error& e) {
    e.at_word("fragment", code);
    throw;
}
}

ShaderPair translate_pair(std::span<const Word> vertex, std::span<const Word> fragment) try {
    ShaderPair result{};
    for (std::size_t i = 0; i < result.vertices.size(); ++i) {
        if (i == vertex.size()) throw Error{"truncated_vertex", i};
        const auto [u, v] = decode_emit(vertex[i], i);
        result.vertices[i] = {2.f*u - 1, 1 - 2.f*v, float(u), float(v)};
    }
    if (vertex.size() > result.vertices.size()) throw Error{"unsupported_vertex_opcode", 3};
    const auto sample = decode_sample(fragment);
    result.gain = sample.gain;
    result.color_op = sample.operation;
    return result;
} catch (Error& e) {
    if (!e.stage) e.at_word("vertex", vertex);
    throw;
}

// Reconstruct the three constant EMIT operands from the portable draw
// record. Never splice guest words, arbitrary floats or strings into MSL.
PairProgram lower_pair(const ShaderPair& pair) {
    PairProgram program{};
    for (std::size_t i = 0; i < pair.vertices.size(); ++i) {
        const auto [x, y, u, v] = pair.vertices[i];
        if ((u != 0 && u != 1) || (v != 0 && v != 1) || x != 2*u - 1 || y != 1 - 2*v)
            throw Error{"invalid_vertex_operand", i, 0, 0, "vertex"};
        program.vertex[i] = {bool(u), bool(v)};
    }
    if (!std::isfinite(pair.gain) || pair.gain < 0 || pair.gain > 1)
        throw Error{"invalid_gain", 1, 0, 0, "fragment"};
    if (pair.color_op > ColorOp::invert)
        throw Error{"unsupported_fragment_opcode", 2, 0, 0, "fragment"};
    program.fragment.rgb = {{}, pair.gain, pair.color_op};
    return program;
}

namespace {
std::string sample(SampleUV op) {
    return "texture2d<float> image [[texture(" + std::to_string(op.texture_slot) + ")]]";
}

std::string fragment(ExportRGBA output) {
    const auto scale = output.rgb;
    return "fragment float4 textured(Varying in [[stage_in]], " + sample(scale.input)
        + ", constant float& gain [[buffer(" + std::to_string(scale.gain_buffer)
        + ")]], constant uint& operation [[buffer(" + std::to_string(scale.operation_buffer)
        + R"()]]) {
    constexpr sampler nearest(coord::normalized, filter::nearest);
    float4 texel = image.sample(nearest, in.uv);
    float3 rgb = texel.rgb;
    if (operation == )" + std::to_string(Word(ColorOp::swap_rb)) + R"(u) rgb = texel.bgr;
    if (operation == )" + std::to_string(Word(ColorOp::invert)) + R"(u) rgb = 1.0f - texel.rgb;
    return float4(rgb * gain, texel.a);
}
)";
}
}

std::string emit_msl(const PairProgram& program) {
    std::string source = R"(#include <metal_stdlib>
using namespace metal;
struct Varying { float4 position [[position]]; float2 uv [[center_perspective]]; };
vertex Varying triangle(uint id [[vertex_id]]) {
    constexpr float2 uv[] = {
)";
    for (auto emit : program.vertex)
        source += "        float2(" + std::to_string(emit.u) + ", " + std::to_string(emit.v) + "),\n";
    source += R"(    };
    float2 clip = uv[id] * float2(2, -2) + float2(-1, 1);
    return {float4(clip, 0, 1), uv[id]};
}
)";
    return source + fragment(program.fragment);
}
}
