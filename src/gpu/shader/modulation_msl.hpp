#pragma once
#include "gpu/shader/half_rtz.hpp"
#include "gpu/shader/modulation.hpp"

#include <string>

namespace ps5::gpu {
// The caller resolves both scalar loads and binds the packed pair and
// phase separately. The supported domain is |UV| <= 16 in normalized
// units, 2^-120 <= amplitude <= 2^120, and at most 256 turns of phase
// including the frequency term. Bind a normalized nearest clamp-to-edge
// sampler and an RGBA UNORM image. Compile without fast math.
inline std::string emit_modulation(const ModulationProgram& program) {
    std::string source = R"(#include <metal_stdlib>
using namespace metal;
struct ModulationInput {
    float4 position [[position]];
    float2 attr0 [[user(attr0)]];
};
)";
    source += emit_half_rtz();
    const auto uv = program.uv();
    source += R"(
fragment float4 pixel_main(ModulationInput in [[stage_in]],
                           texture2d<float> image [[texture(0)]],
                           sampler state [[sampler(0)]],
                           constant float2& parameters [[buffer(0)]],
                           constant float& phase [[buffer(1)]]) {
    #pragma clang fp contract(off)
    float u = in.attr0.)";
    source += "xy"[uv[0].channel];
    source += ";\n    float v = in.attr0.";
    source += "xy"[uv[1].channel];
    source += ";\n    float to_turns = as_type<float>(" + std::to_string(program.turns_bits()) + "u);\n";
    source += R"(
    float amplitude = parameters.x;
    float twice = 2.0f * amplitude;
    float bias = twice - 1.0f;
    float reciprocal = 1.0f / twice;
    float angle = parameters.y * v + phase;
    float left = u * reciprocal;
    float shifted = u + bias;
    float turns = to_turns * angle;
    left = max(0.0f, left);
    float right = clamp(-reciprocal * shifted + 1.0f, 0.0f, 1.0f);
    float wave = precise::sin(6.283185307179586f * turns);
    float weight = min(right, left);
    float displacement = amplitude * wave;
    float adjusted = weight * displacement + u;
    // Preserve the original V in the phase and U in both weights. Only
    // the sampler clamps the final coordinates to the texture edges.
    float4 texel = image.sample(state, float2(adjusted, v));
    return float4(guest_half_rtz(texel.r), guest_half_rtz(texel.g),
                  guest_half_rtz(texel.b), guest_half_rtz(texel.a));
}
)";
    return source;
}
}
