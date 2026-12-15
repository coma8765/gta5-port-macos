#pragma once
#include "gpu/shader/alpha_composite.hpp"
#include "gpu/shader/half_rtz.hpp"

namespace ps5::gpu {
// Append emit_primitive(..., PrimitiveRoute::modulation_param1). The host
// binds three RGBA UNORM textures in guest descriptor order, one normalized
// nearest clamp-to-edge sampler, and compiles without fast math.
inline std::string emit_alpha_composite(const AlphaCompositeProgram& program) {
    std::string source = R"(#include <metal_stdlib>
using namespace metal;
struct ModulationInput {
    float4 position [[position]];
    float2 attr0 [[user(attr0)]];
};
)";
    source += emit_half_rtz();
    source += R"(
fragment float4 pixel_main(ModulationInput in [[stage_in]],
                           texture2d<float> image0 [[texture(0)]],
                           texture2d<float> image1 [[texture(1)]],
                           texture2d<float> image2 [[texture(2)]],
                           sampler state [[sampler(0)]]) {
    float2 uv = in.attr0.xy;
)";
    for (const auto& sample : program.samples()) {
        const auto slot = std::to_string(sample.resource_sgpr / 8);
        source += "    float a" + slot + " = image" + slot + ".sample(state, uv).a;\n";
    }
    source += "    return float4(";
    for (const auto& lane : program.rgba()) {
        if (!lane.sample) source += "1.0f";
        else source += ", guest_half_rtz(a" + std::to_string(lane.sample->resource_sgpr / 8) + ")";
    }
    return source + ");\n}\n";
}
}
