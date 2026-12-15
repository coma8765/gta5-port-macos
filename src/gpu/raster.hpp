#pragma once
#include "gpu/commands.hpp"

#include <bit>
#include <cmath>

namespace ps5::gpu {
struct RasterState {
    double x, y, width, height;
    Word left, top, scissor_width, scissor_height;
    bool source_over;
    Word vertex_count = 3;
    Word first_vertex = 0;
};

// Reject invalid encoder arguments even when called with a hand-built state.
inline void validate_raster(const RasterState& r, Word width, Word height, std::size_t offset) {
    if (!ordered_draw_range(r.vertex_count, r.first_vertex))
        throw Error{"unsupported_draw", offset};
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
// One viewport, one scissor, fixed depth range [0,1], triangle list, MRT0.
inline RasterState resolve_raster(const CommandEvent& draw, Word width, Word height) {
    if (draw.kind != CommandKind::draw || !ordered_draw_range(draw.count, draw.first_vertex()))
        throw Error{"unsupported_draw", draw.offset};
    if (draw.require(0xc242) != 4) throw Error{"unsupported_topology", draw.offset};

    auto fp = [&](Word reg) -> double { return std::bit_cast<float>(draw.require(reg)); };
    const double sx = fp(0xa10f), ox = fp(0xa110);
    const double sy = fp(0xa111), oy = fp(0xa112);
    if (fp(0xa113) != 1 || fp(0xa114) != 0)
        throw Error{"unsupported_viewport", draw.offset};

    // Scissor TL must disable the window offset. Both pairs use 15-bit
    // coordinates and an exclusive bottom-right edge.
    const Word tl = draw.require(0xa094), br = draw.require(0xa095);
    const Word left = tl & 0x7fff, top = (tl >> 16) & 0x7fff;
    const Word right = br & 0x7fff, bottom = br >> 16;
    if ((tl & 0x80008000) != 0x80000000 || (br & 0x80008000) ||
        right <= left || bottom <= top)
        throw Error{"unsupported_scissor", draw.offset};

    // Separate alpha, ADD, RGB=(SRC_ALPHA, INV_SRC_ALPHA),
    // alpha=(ONE, INV_SRC_ALPHA). Reject all other enabled modes.
    const Word blend = draw.require(0xa1e0);
    // ENABLE may be cleared without resetting the previous factors. Keep
    // bits 13..15 reserved and reject DISABLE_ROP3 in either mode.
    const bool enabled = (blend & (1u << 30)) != 0;
    if ((blend & 0x8000e000) || (enabled && blend != 0x65010504))
        throw Error{"unsupported_blend", draw.offset};

    RasterState result{ox - sx, oy + sy, 2 * sx, -2 * sy,
                       left, top, right - left, bottom - top, enabled, draw.count, draw.first_vertex()};
    validate_raster(result, width, height, draw.offset);
    return result;
}
}
