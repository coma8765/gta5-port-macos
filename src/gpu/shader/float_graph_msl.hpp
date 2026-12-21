#pragma once
#include "gpu/shader/float_graph.hpp"
#include "gpu/shader/half_rtz.hpp"

namespace ps5::gpu::graph_detail {
inline std::string variable(Word id) { return "r" + std::to_string(id); }

// Emit the straight-line definitions before appending the profile's
// export. Safe math and disabled contraction preserve separate MAD/MAC
// rounding. Only FMAC explicitly requests a fused multiply-add.
inline std::string emit_graph(std::span<const FloatNode> graph, bool with_color) {
    using enum FloatOp;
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
                           constant float& phase [[buffer(1)]])";
    if (with_color) source += ",\n                           constant float4& color [[buffer(2)]]";
    source += ") {\n    #pragma clang fp contract(off)\n";
    Word next = 1;
    for (const auto& n : graph) {
        const auto a = variable(n.a), b = variable(n.b), c = variable(n.c);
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
        case truncate: rhs = "trunc(" + a + ")"; break;
        case round_even: rhs = "rint(" + a + ")"; break;
        case ceil: rhs = "ceil(" + a + ")"; break;
        case floor: rhs = "floor(" + a + ")"; break;
        case fraction: rhs = a + " - floor(" + a + ")"; break;
        case greater: rhs = a + " > " + b; break;
        case select: rhs = a + " ? " + c + " : " + b; break;
        case minimum: rhs = "min(" + a + ", " + b + ")"; break;
        case fmac: rhs = "fma(" + a + ", " + b + ", " + c + ")"; break;
        case saturate: rhs = "clamp(" + a + ", 0.0f, 1.0f)"; break;
        case less: rhs = a + " < " + b; break;
        case channel: rhs = "color[" + std::to_string(n.bits) + "]"; break;
        case sampled_alpha:
            rhs = "image.sample(state, float2(" + a + ", " + b + ")).a";
            break;
        }
        source += (n.op == greater || n.op == less) ? "    bool " : "    float ";
        source += variable(next++) + " = " + rhs + ";\n";
    }
    return source;
}
}
