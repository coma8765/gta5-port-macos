#pragma once
#include "gpu/shader/half_rtz.hpp"
#include "gpu/shader/interpolation.hpp"

#include <optional>
#include <string>

namespace ps5::gpu {
namespace interpolation_msl {
// A generated vertex stage supplies perspective-correct ATTR0 and ATTR1.
// The caller maps the decoded texture and sampler descriptors to slot zero.
// Both attributes and the filtered texture channels must be normalized.
inline std::string emit(const InterpolationProgram& program,
                        std::optional<std::array<Word, 3>> key) {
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
)";
    if (key) {
        // The decoded EXEC mask removes only exact RGB matches. Keep the
        // sample unconditional for derivatives and compare before modulation.
        const auto [r, g, b] = *key;
        auto component = [](Word bit) { return bit ? "1.0f" : "0.0f"; };
        source += std::string("    if (all(texel.rgb == float3(") +
                  component(r) + ", " + component(g) + ", " + component(b) +
                  "))) discard_fragment();\n";
    }
    source += "    return float4(\n";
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

inline std::string emit_interpolation(const InterpolationProgram& program) {
    return interpolation_msl::emit(program, std::nullopt);
}
}
