#pragma once
#include "gpu/shader/float_graph_msl.hpp"
#include "gpu/shader/procedural.hpp"

namespace ps5::gpu {
// Call validate_inputs with the actual parameters and UV bounds for each
// draw. Bind an RGBA UNORM image and normalized nearest clamp sampler.
// As for modulation, MAD/MAC use legacy separate multiplication and addition.
// Compile without fast math to preserve that order and signed literals.
inline std::string emit_procedural(const ProceduralProgram& program) {
    auto source = graph_detail::emit_graph(program.nodes(), false);
    using graph_detail::variable;
    const auto uv = program.uv();
    source += "    float2 uv = float2(" + variable(uv[0]) + ", " + variable(uv[1]) + ");\n";
    source += R"(    float3 rgb = image.sample(state, uv).rgb;
    return float4(guest_half_rtz(rgb.r), guest_half_rtz(rgb.g),
                  guest_half_rtz(rgb.b), 1.0f);
}
)";
    return source;
}
}
