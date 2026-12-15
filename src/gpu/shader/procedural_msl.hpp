#pragma once
#include "gpu/shader/half_rtz.hpp"
#include "gpu/shader/procedural.hpp"

namespace ps5::gpu {
// Call validate_inputs with the actual parameters and UV bounds for each
// draw. Bind an RGBA UNORM image and normalized nearest clamp sampler.
// As for modulation, MAD/MAC use legacy separate multiplication and addition.
// Compile without fast math to preserve that order and signed literals.
inline std::string emit_procedural(const ProceduralProgram& program) {
    using enum ProceduralOp;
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
                           constant float2& parameters [[buffer(0)]],
                           constant float& phase [[buffer(1)]]) {
    #pragma clang fp contract(off)
)";
    auto name = [](Word id) { return "r" + std::to_string(id); };
    Word next = 1;
    for (const auto& n : program.nodes()) {
        const auto a = name(n.a), b = name(n.b), c = name(n.c);
        std::string rhs;
        switch (n.op) {
        case u: rhs = "in.attr0.x"; break;
        case v: rhs = "in.attr0.y"; break;
        case width: rhs = "parameters.x"; break;
        case height: rhs = "parameters.y"; break;
        case phase: rhs = "phase"; break;
        case constant: rhs = "as_type<float>(" + std::to_string(n.bits) + "u)"; break;
        case reciprocal: rhs = "1.0f / " + a; break;
        case negative: rhs = "-" + a; break;
        case absolute: rhs = "abs(" + a + ")"; break;
        case add: rhs = a + " + " + b; break;
        case subtract: rhs = a + " - " + b; break;
        case multiply: rhs = a + " * " + b; break;
        case maximum: rhs = "max(" + a + ", " + b + ")"; break;
        case mad: rhs = a + " * " + b + " + " + c; break;
        case ceil: rhs = "ceil(" + a + ")"; break;
        case floor: rhs = "floor(" + a + ")"; break;
        case fraction: rhs = a + " - floor(" + a + ")"; break;
        case greater: rhs = a + " > " + b; break;
        case select: rhs = a + " ? " + c + " : " + b; break;
        default: throw Error{"invalid_procedural_node", n.offset};
        }
        source += n.op == greater ? "    bool " : "    float ";
        source += name(next++) + " = " + rhs + ";\n";
    }
    const auto uv = program.uv();
    source += "    float2 uv = float2(" + name(uv[0]) + ", " + name(uv[1]) + ");\n";
    source += R"(    float3 rgb = image.sample(state, uv).rgb;
    return float4(guest_half_rtz(rgb.r), guest_half_rtz(rgb.g),
                  guest_half_rtz(rgb.b), 1.0f);
}
)";
    return source;
}
}
