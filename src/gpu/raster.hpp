#pragma once
#include "gpu/commands.hpp"

#include <bit>
#include <cmath>

namespace ps5::gpu {
enum class BlendMode : unsigned { disabled, source_over, max_alpha, additive };
inline constexpr unsigned blend_mode_count = 4;
enum class WindowOffset { unknown, verified_reset_zero };

// CB_BLEND0_CONTROL factors and combine functions supported by Metal
// without blend constants or a second fragment color export.
enum class BlendFactor : Word {
    zero, one, source_color, one_minus_source_color, source_alpha,
    one_minus_source_alpha, destination_alpha, one_minus_destination_alpha,
    destination_color, one_minus_destination_color, source_alpha_saturated
};
enum class BlendOperation : Word { add, subtract, minimum, maximum, reverse_subtract };
struct BlendEquation {
    BlendFactor source = BlendFactor::one;
    BlendFactor destination = BlendFactor::zero;
    BlendOperation operation = BlendOperation::add;
    bool operator==(const BlendEquation&) const = default;
};
struct BlendEquations {
    bool enabled{};
    BlendEquation color, alpha;
};

inline BlendEquations decode_blend_equations(Word control, std::size_t offset) {
    if (control & 0x8000e000u) throw Error{"unsupported_blend", offset};
    if (!(control & 0x40000000u)) return {};
    const auto decode = [&](Word half) {
        const auto source = static_cast<BlendFactor>(half & 31);
        const auto destination = static_cast<BlendFactor>((half >> 8) & 31);
        const auto operation = static_cast<BlendOperation>((half >> 5) & 7);
        if (source > BlendFactor::source_alpha_saturated ||
            destination > BlendFactor::source_alpha_saturated ||
            operation > BlendOperation::reverse_subtract)
            throw Error{"unsupported_blend", offset};
        return BlendEquation{source, destination, operation};
    };
    const Word alpha = control & 0x20000000u ? control >> 16 : control;
    return {true, decode(control), decode(alpha)};
}

// CB_TARGET_MASK selects the stored MRT0 channels. Both supported
// attachments still require a full RGBA export in CB_SHADER_MASK.
inline void validate_write_mask(Word mask, std::size_t offset) {
    if (mask != 15 && mask != 14) throw Error{"unsupported_color_mask", offset};
}

inline Word resolve_write_mask(const CommandEvent& draw) {
    const Word mask = draw.require(0xa08e);
    validate_write_mask(mask, draw.offset);
    if (draw.require(0xa08f) != 15) throw Error{"unsupported_color_mask", draw.offset};
    return mask;
}

struct RasterState {
    double x, y, width, height;
    Word left, top, scissor_width, scissor_height;
    BlendMode blend = BlendMode::disabled;
    Word vertex_count = 3;
    Word first_vertex = 0;
    PrimitiveTopology topology = PrimitiveTopology::triangle_list;
    std::optional<BlendEquations> blend_equations;
};

inline void validate_primitive_list(PrimitiveTopology topology, Word count, Word first, std::size_t offset,
                                    FramePolicy policy = FramePolicy::profiled) {
    if (topology != PrimitiveTopology::line_list && topology != PrimitiveTopology::triangle_list)
        throw Error{"unsupported_topology", offset};
    const Word vertices = topology == PrimitiveTopology::line_list ? 2 : 3;
    const bool valid_range = policy == FramePolicy::generic ? generic_draw_range(count, first)
                                                           : ordered_draw_range(count, first);
    if (!valid_range || count % vertices)
        throw Error{"unsupported_draw", offset};
}

inline void validate_raster_bounds(const RasterState& r, Word width, Word height, std::size_t offset) {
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

// Reject invalid encoder arguments even when called with a hand-built state.
inline void validate_raster(const RasterState& r, Word width, Word height, std::size_t offset,
                            FramePolicy policy = FramePolicy::profiled) {
    if (static_cast<unsigned>(r.blend) >= blend_mode_count)
        throw Error{"unsupported_blend", offset};
    validate_primitive_list(r.topology, r.vertex_count, r.first_vertex, offset, policy);
    validate_raster_bounds(r,width,height,offset);
}

// GFX10.3 PA_CL_VPORT_*, PA_SC_VPORT_SCISSOR_0_*, CB_BLEND0_CONTROL
// and VGT_PRIMITIVE_TYPE. Register offsets are absolute dword indices.
// One viewport, one scissor, fixed depth range [0,1], line or triangle list, MRT0.
inline RasterState resolve_raster(const CommandEvent& draw, Word width, Word height,
                                  WindowOffset initial = WindowOffset::unknown,
                                  FramePolicy policy = FramePolicy::profiled) {
    if (draw.kind != CommandKind::draw) throw Error{"unsupported_draw", draw.offset};
    const auto topology = static_cast<PrimitiveTopology>(draw.require(0xc242));
    validate_primitive_list(topology, draw.count, draw.first_vertex(), draw.offset, policy);

    auto fp = [&](Word reg) -> double { return std::bit_cast<float>(draw.require(reg)); };
    const double sx = fp(0xa10f), ox = fp(0xa110);
    const double sy = fp(0xa111), oy = fp(0xa112);
    if (fp(0xa113) != 1 || fp(0xa114) != 0)
        throw Error{"unsupported_viewport", draw.offset};

    Word left = 0, top = 0, right = width, bottom = height;
    const auto intersect_scissor = [&](Word tl, Word br, bool screen) {
        const Word mask = screen ? 0xffff : 0x7fff;
        const Word x = tl & mask, y = (tl >> 16) & mask;
        const Word end_x = br & mask, end_y = (br >> 16) & mask;
        if (!screen) {
            if ((tl & 0x8000) || (br & 0x80008000))
                throw Error{"unsupported_scissor", draw.offset};
            if (!(tl & 0x80000000)) {
                const auto window = draw.get(0xa080);
                if (!window && initial != WindowOffset::verified_reset_zero)
                    throw Error{"unknown_window_offset", draw.offset};
                if (window && *window != 0)
                    throw Error{"unsupported_window_offset", draw.offset};
            }
        }
        if (policy == FramePolicy::profiled && (end_x > width || end_y > height))
            throw Error{"unsupported_scissor", draw.offset};
        left = std::max(left, x);
        top = std::max(top, y);
        right = std::min(right, end_x);
        bottom = std::min(bottom, end_y);
    };
    constexpr std::array<Word, 3> global_scissors{0xa00c, 0xa081, 0xa090};
    const bool has_global_scissors = policy == FramePolicy::generic &&
        std::ranges::any_of(global_scissors, [&](Word base) { return draw.get(base) || draw.get(base + 1); });
    if (has_global_scissors) {
        for (const auto base : global_scissors)
            intersect_scissor(draw.require(base), draw.require(base + 1), base == 0xa00c);
    }
    // Viewport-only captures can omit the mode register. An explicit set
    // of global scissors requires the corresponding mode and all three pairs.
    const Word mode = has_global_scissors ? draw.require(0xa292) : draw.get(0xa292).value_or(2);
    if (policy == FramePolicy::profiled || (mode & 2u))
        intersect_scissor(draw.require(0xa094), draw.require(0xa095), false);
    if (right <= left || bottom <= top) throw Error{"unsupported_scissor", draw.offset};

    // AMD PAL gfx9_plus_merged_registers.h CB_BLEND0_CONTROL and
    // gfx9_plus_merged_enum.h CombFunc. All enabled profiles use RGB
    // ADD with SRC_ALPHA. The additive profile uses ONE for destination
    // RGB and both alpha factors. ALPHA_COMB_FCN[23:21] = 3 selects MAX.
    const Word control = draw.require(0xa1e0);
    BlendMode blend = BlendMode::disabled;
    std::optional<BlendEquations> equations;
    if (policy == FramePolicy::generic) equations = decode_blend_equations(control, draw.offset);
    else if (control == 0x65010504) blend = BlendMode::source_over;
    else if (control == 0x61610504) blend = BlendMode::max_alpha;
    else if (control == 0x61010104) blend = BlendMode::additive;
    // ENABLE clear ignores factors, including the observed 0x21010101.
    // Still reject reserved bits and DISABLE_ROP3.
    else if (control & 0xc000e000) throw Error{"unsupported_blend", draw.offset};

    RasterState result{ox - sx, oy + sy, 2 * sx, -2 * sy,
                       left, top, right - left, bottom - top, blend, draw.count, draw.first_vertex(),
                       topology, equations};
    validate_raster(result, width, height, draw.offset, policy);
    return result;
}
}
