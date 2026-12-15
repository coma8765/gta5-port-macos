#pragma once
#include "gpu/shader/half_rtz.hpp"
#include "gpu/shader/interpolation.hpp"

#include <string>

namespace ps5::gpu {
// A generated vertex stage supplies perspective-correct ATTR0 and ATTR1.
// The caller maps the decoded texture and sampler descriptors to slot zero.
// Both attributes and the filtered texture channels must be normalized.
inline std::string emit_interpolation(const InterpolationProgram& program) {
    std::string source = R"(#include <metal_stdlib>
using namespace metal;
struct Interpolated {
    float4 position [[position]];
    float4 attr0 [[user(attr0)]];
    float4 attr1 [[user(attr1)]];
};
)";
    source += emit_half_rtz();
    auto input = [](InterpolationInput value) {
        return "in.attr" + std::to_string(value.attribute) + "." + "xyzw"[value.channel];
    };
    // The checked fragment executes the sample unconditionally. Metal
    // interpolates the varyings before evaluating implicit derivatives.
    const auto uv = program.uv();
    source += R"(
fragment float4 pixel_main(Interpolated in [[stage_in]],
                           texture2d<float> image [[texture(0)]],
                           sampler state [[sampler(0)]]) {
    float2 uv = float2()" + input(uv[0]) + ", " + input(uv[1]) + R"();
    float4 texel = image.sample(state, uv);
    return float4(
)";
    const auto rgba = program.rgba();
    for (std::size_t i = 0; i < rgba.size(); ++i) {
        const auto& product = rgba[i];
        source += "        guest_half_rtz(texel.";
        source += "rgba"[product.sampled];
        source += " * " + input(product.input) + ")";
        source += i + 1 == rgba.size() ? ");\n" : ",\n";
    }
    return source + "}\n";
}
}
