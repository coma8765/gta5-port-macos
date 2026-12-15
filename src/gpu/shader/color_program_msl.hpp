#pragma once
#include "gpu/shader/color_program.hpp"
#include "gpu/shader/float_graph_msl.hpp"

namespace ps5::gpu {
// Validate the three scalar loads and UV bounds before each draw. The
// sampled texture is RGBA UNORM with normalized nearest clamp addressing.
// The decoder requires saturation on each exported color lane.
inline std::string emit_color_program(const ColorProgram& program) {
    auto source = graph_detail::emit_graph(program.nodes(), true);
    source += "    return float4(";
    for (Word id : program.rgb())
        source += "guest_half_rtz(" + graph_detail::variable(id) + "), ";
    source += "1.0f);\n}\n";
    return source;
}
}
