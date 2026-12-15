#pragma once
#include "gpu/shader/filter.hpp"
#include "gpu/shader/half_rtz.hpp"

namespace ps5::gpu {
// Compile without fast math and append emit_primitive(...,
// PrimitiveRoute::modulation_param1). The host supplies a normalized
// RGBA UNORM texture and sampler, finite normalized coordinates, and the
// checked scalar load in buffer(0). Inputs must keep all offsets finite.
// The reciprocal uses Metal FP32 precision, not a bit-exact guest RCP.
inline std::string emit_filter(const FilterProgram& program) {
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
                           texture2d<float> image [[texture(0)]],
                           sampler state [[sampler(0)]],
                           constant float& spacing [[buffer(0)]]) {
    #pragma clang fp contract(off)
    float2 uv = in.attr0;
    float inverse = 1.0f / float(image.)";
    const bool horizontal = program.axis() == FilterAxis::horizontal;
    source += horizontal ? "get_width());\n" : "get_height());\n";
    source += "    float delta = spacing * inverse;\n";
    // Emit the validated coordinate graph in issue order. Each offset
    // applies to exactly one component, leaving the other UV unchanged.
    for (const auto& sample : program.samples()) {
        const auto n = sample.tap;
        const auto coord = std::string("uv") + std::to_string(n+3);
        source += "    float2 " + coord + " = uv;\n";
        if (n != 0) {
            source += "    " + coord + (horizontal ? ".x" : ".y") + " += ";
            if (n == -1) source += "-spacing * inverse";
            else if (n == 1) source += "delta";
            else source += std::to_string(n) + ".0f * delta";
            source += ";\n";
        }
        source += "    float4 t" + std::to_string(n+3) + " = image.sample(state, " + coord + ");\n";
    }
    const auto weights = program.weights();
    for (size_t i = 0; i < weights.size(); ++i)
        source += "    float w" + std::to_string(i) + " = as_type<float>(" +
                  std::to_string(weights[i]) + "u);\n";
    // V_MADMK_F32 rounds the product before addition. Keep the two
    // outside taps paired and avoid a reassociated dot product.
    source += R"(
    float4 sum = t1 * w2;
    sum = t2 * w1 + sum;
    sum = t3 * w0 + sum;
    sum = t4 * w1 + sum;
    sum = t5 * w2 + sum;
    sum = (t0 + t6) * w3 + sum;
    // The validated gain keeps any overshoot below the next half after
    // one. Reducing such values to one leaves the RTZ result unchanged.
    sum = min(sum, 1.0f);
    return float4(guest_half_rtz(sum.r), guest_half_rtz(sum.g),
                  guest_half_rtz(sum.b), guest_half_rtz(sum.a));
}
)";
    return source;
}
}
