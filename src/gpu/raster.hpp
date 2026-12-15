#pragma once
#include "gpu/commands.hpp"

#include <bit>
#include <cmath>

namespace ps5::gpu {
enum class BlendMode : unsigned { disabled, source_over, max_alpha };
inline constexpr unsigned blend_mode_count = 3;
// VGT_PRIMITIVE_TYPE values in the observed UC bank.
enum class PrimitiveTopology : Word { line_list = 2, triangle_list = 4 };
enum class WindowOffset { unknown, verified_reset_zero };

struct RasterState {
    double x, y, width, height;
    Word left, top, scissor_width, scissor_height;
    BlendMode blend = BlendMode::disabled;
    Word vertex_count = 3;
    Word first_vertex = 0;
    PrimitiveTopology topology = PrimitiveTopology::triangle_list;
};

inline void validate_primitive_list(PrimitiveTopology topology, Word count, Word first, std::size_t offset) {
    if (topology != PrimitiveTopology::line_list && topology != PrimitiveTopology::triangle_list)
        throw Error{"unsupported_topology", offset};
    const Word vertices = topology == PrimitiveTopology::line_list ? 2 : 3;
    if (!ordered_draw_range(count, first) || count % vertices)
        throw Error{"unsupported_draw", offset};
}

// Reject invalid encoder arguments even when called with a hand-built state.
inline void validate_raster(const RasterState& r, Word width, Word height, std::size_t offset) {
    if (static_cast<unsigned>(r.blend) >= blend_mode_count)
        throw Error{"unsupported_blend", offset};
    validate_primitive_list(r.topology, r.vertex_count, r.first_vertex, offset);
    if (!width || !height || width > 16384 || height > 16384 ||
        !std::isfinite(r.x) || !std::isfinite(r.y) ||
        !std::isfinite(r.width) || !std::isfinite(r.height) ||
        r.x < 0 || r.y < 0 || r.width <= 0 || r.height <= 0 ||
        r.width > width - r.x || r.height > height - r.y)
        throw Error{"unsupported_viewport", offset};
    if (!r.scissor_width || !r.scissor_height || r.left >= width || r.top >= height ||
        r.scissor_width > width - r.left || r.scissor_height > height - r.top)
        throw Error{"unsupported_scissor", offset};
}

// GFX10.3 PA_CL_VPORT_*, PA_SC_VPORT_SCISSOR_0_*, CB_BLEND0_CONTROL
// and VGT_PRIMITIVE_TYPE. Register offsets are absolute dword indices.
// One viewport, one scissor, fixed depth range [0,1], line or triangle list, MRT0.
inline RasterState resolve_raster(const CommandEvent& draw, Word width, Word height,
                                  WindowOffset initial = WindowOffset::unknown) {
    if (draw.kind != CommandKind::draw) throw Error{"unsupported_draw", draw.offset};
    const auto topology = static_cast<PrimitiveTopology>(draw.require(0xc242));
    validate_primitive_list(topology, draw.count, draw.first_vertex(), draw.offset);

    auto fp = [&](Word reg) -> double { return std::bit_cast<float>(draw.require(reg)); };
    const double sx = fp(0xa10f), ox = fp(0xa110);
    const double sy = fp(0xa111), oy = fp(0xa112);
    if (fp(0xa113) != 1 || fp(0xa114) != 0)
        throw Error{"unsupported_viewport", draw.offset};

    // A clear WINDOW_OFFSET_DISABLE bit makes PA_SC_WINDOW_OFFSET live.
    // An explicit register write supersedes any verified initial state.
    const Word tl = draw.require(0xa094), br = draw.require(0xa095);
    const Word left = tl & 0x7fff, top = (tl >> 16) & 0x7fff;
    const Word right = br & 0x7fff, bottom = br >> 16;
    if ((tl & 0x8000) || (br & 0x80008000) ||
        right <= left || bottom <= top)
        throw Error{"unsupported_scissor", draw.offset};

    if (!(tl & 0x80000000)) {
        const auto window = draw.get(0xa080);
        if (!window && initial != WindowOffset::verified_reset_zero)
            throw Error{"unknown_window_offset", draw.offset};
        if (window && *window != 0)
            throw Error{"unsupported_window_offset", draw.offset};
    }

    // AMD PAL gfx9_plus_merged_registers.h CB_BLEND0_CONTROL and
    // gfx9_plus_merged_enum.h CombFunc. Both enabled profiles use RGB
    // ADD with SRC_ALPHA and INV_SRC_ALPHA. ALPHA_COMB_FCN[23:21] = 3
    // selects MAX with both factors ONE in the second profile.
    const Word control = draw.require(0xa1e0);
    BlendMode blend = BlendMode::disabled;
    if (control == 0x65010504) blend = BlendMode::source_over;
    else if (control == 0x61610504) blend = BlendMode::max_alpha;
    // ENABLE clear ignores factors, including the observed 0x21010101.
    // Still reject reserved bits and DISABLE_ROP3.
    else if (control & 0xc000e000) throw Error{"unsupported_blend", draw.offset};

    RasterState result{ox - sx, oy + sy, 2 * sx, -2 * sy,
                       left, top, right - left, bottom - top, blend, draw.count, draw.first_vertex(), topology};
    validate_raster(result, width, height, draw.offset);
    return result;
}
}
