#pragma once

#include "gpu/indexed_queue.hpp"
#include "gpu/indexed_mesh.hpp"
#include "gpu/raster.hpp"

#include <algorithm>
#include <array>

namespace ps5::gpu {
struct IndexedRaster {
    RasterState raster;
    Word write_mask;
    bool cull_back;
    bool front_clockwise;
};

namespace indexed_raster_detail {
// Single-sample triangles. The reducer must start at
// queue initialization or carry all previous writes. Optional CX defaults
// follow AnyPS5 7251c7a8 QueueState.hpp BuildInitialContextRegisters.
template<bool Mesh, bool Dual = false, bool PostDepth = false>
inline IndexedRaster decode(const IndexedDrawStep& draw, Word width, Word height) {
    const auto at = draw.indices.draw_offset;
    const auto read = [&](Word reg) { return register_value(draw.registers, reg); };
    const auto require = [&](Word reg) {
        const auto value = read(reg);
        if (!value) throw Error{"missing_indexed_register", at, reg, 4};
        return *value;
    };
    const auto expect = [&](Word reg, Word initial, const char* reason) {
        if (read(reg).value_or(initial) != initial) throw Error{reason, at, reg, 4};
    };
    const auto topology = static_cast<PrimitiveTopology>(require(0xc242));
    if constexpr (Mesh) {
        if (indexed_mesh_plan(draw).outputPrimitiveSize != 3)
            throw Error{"unsupported_topology",at};
    } else if (draw.indices.automatic) {
        // Type-2 primitive binaries may still be routed to the mesh stage.
        const auto stages = require(0xa2d5);
        if (stages & 0x20u) throw Error{"unsupported_indexed_mesh_route",at};
        if (!(stages & 0x2000u) || ((stages & ~0x0247a010u) && stages != 0x02002008u))
            throw Error{"unsupported_vertex_routing",at};
    }
    // Automatic strips cannot contain guest primitive restart indices.
    const bool strip = draw.indices.automatic && topology == PrimitiveTopology::triangle_strip;
    if (!strip && topology != PrimitiveTopology::triangle_list)
        throw Error{"unsupported_topology", at};
    // Indexed offsets select index bytes, not a consecutive vertex range.
    // The vertex base is applied independently by effective_indices().
    // The postprocess entry separately validates DB planes, operations,
    // aliases and dimensions. Never infer depth-free from a color mask.
    static_assert(!PostDepth || (!Mesh && !Dual));
    if (bool(require(0xa200)) != PostDepth || require(0xa203) != 0x10)
        throw Error{"unsupported_depth_stencil", at};
    expect(0xa000, 0, "unsupported_depth_stencil");
    if (require(0xa2f8)) throw Error{"unsupported_multisampling", at};
    expect(0xa30e, UINT32_MAX, "unsupported_sample_mask");
    expect(0xa30f, UINT32_MAX, "unsupported_sample_mask");
    expect(0xa202, 0xcc0010, "unsupported_color_control");
    const auto mask = require(0xa08e);
    // State.cpp ColorWriteMask: exports to disabled targets cannot write.
    const auto info = read(0xa31c);
    Word channels = 15;
    if constexpr (!Mesh) {
        if (info == 0x8004) channels = 1;
        else if (info == 0x40714) channels = 3;
    }
    const bool half_float = info == 0x10040730;
    const bool rgb_only = !Mesh && half_float && mask == 7;
    // These partial writes use an unblended FP16_ABGR export. Preserve
    // display alpha or the first two plain-half channels, respectively.
    const bool partial = !Mesh && !Dual &&
        ((info == 0xa828 && mask == 7) || (info == 0x40730 && mask == 12)) &&
        read(0xa08f) == 15 && read(0xa1c5) == 4;
    if constexpr (Dual) {
        static_assert(!Mesh);
        if (mask != 0xff || require(0xa08f) != mask || require(0xa1c5) != 0x49)
            throw Error{"unsupported_dual_color_mask",at};
    } else if constexpr (Mesh) {
        if ((mask != 15 && mask != 255) || require(0xa08f) != mask)
            throw Error{"unsupported_mesh_color_mask", at};
    } else if constexpr (PostDepth) {
        const auto control = require(0xa200);
        if (control == 0x701) {
            if (mask || require(0xa08f) != 15 || require(0xa1c5) != 4)
                throw Error{"unsupported_color_mask",at};
        } else if (control == 0x763) {
            if (mask != 15 || require(0xa08f) != 0xffff || require(0xa1c5) != 0x4444)
                throw Error{"unsupported_color_mask",at};
        } else if (mask != (control == 0x16 ? 15u : 12u) ||
                   require(0xa08f) != 15 || require(0xa1c5) != 4)
            throw Error{"unsupported_color_mask",at};
    } else if ((!partial && !rgb_only && mask != 15 && mask != channels) || (require(0xa08f) & channels) != channels)
        throw Error{"unsupported_color_mask", at};
    const auto blend = decode_blend_equations(require(0xa1e0), at);
    // Straight-alpha RGB with separate coverage accumulation. Keep both
    // equations for Metal, including the destination-dependent alpha factor.
    constexpr BlendEquation rgb{BlendFactor::source_alpha, BlendFactor::one_minus_source_alpha,
                                BlendOperation::add};
    constexpr BlendEquation alpha{BlendFactor::one_minus_destination_alpha, BlendFactor::one,
                                  BlendOperation::add};
    // Source-over can encode coverage as As + Ad*(1-As) as well as
    // As*(1-Ad) + Ad. Preserve the requested factors for Metal rounding.
    constexpr BlendEquation over{BlendFactor::one, BlendFactor::one_minus_source_alpha,
                                 BlendOperation::add};
    constexpr BlendEquation sum{BlendFactor::one, BlendFactor::one, BlendOperation::add};
    // RGBA16Float supports additive accumulation on all four channels.
    // RGB-only compositing can also weight the destination by source
    // alpha. Preserve that factor and leave alpha masked off.
    const bool additive = (Mesh || half_float) && blend.color == sum && blend.alpha == sum;
    constexpr BlendEquation weighted{BlendFactor::one,BlendFactor::source_alpha,BlendOperation::add};
    const bool composite = rgb_only && blend.color == weighted && blend.alpha == BlendEquation{};
    // State.cpp blendFactor: destination-color multiplication leaves alpha
    // masked. The full-channel pass uses source alpha for both destination
    // terms and contributes zero source alpha.
    constexpr BlendEquation multiply{BlendFactor::destination_color,BlendFactor::zero,BlendOperation::add};
    constexpr BlendEquation attenuate{BlendFactor::zero,BlendFactor::source_alpha,BlendOperation::add};
    const bool postprocess = !Mesh && !Dual && half_float && (read(0xa1c5).value_or(0) & 15) == 4 &&
        ((mask == 7 && blend.color == multiply && blend.alpha == BlendEquation{}) ||
         (mask == 15 && blend.color == weighted && blend.alpha == attenuate));
    const bool coverage = !Mesh && blend.color == rgb && (blend.alpha == alpha || blend.alpha == over);
    if constexpr (PostDepth) {
        // RGB accumulation or straight alpha. Both attenuate the existing
        // alpha by (1-As), without adding any source alpha.
        constexpr BlendEquation fade{BlendFactor::zero,BlendFactor::one_minus_source_alpha,BlendOperation::add};
        if (require(0xa200) == 0x763 ?
            (!blend.enabled || (blend.color != sum && blend.color != rgb) || blend.alpha != fade) :
            blend.enabled)
            throw Error{"unsupported_blend",at};
    } else if (blend.enabled && (partial || !(additive || composite || postprocess || coverage)))
        throw Error{"unsupported_blend", at};

    // State.cpp DecodeState: filled faces, first provoking vertex, no
    // polygon offset. FACE is clockwise when bit 2 is set.
    const Word mode = require(0xa205);
    if ((mode & ~6u) != 0x240) throw Error{"unsupported_raster_mode", at};
    expect(0xa2f9, 0x2d, "unsupported_raster_mode");
    expect(0xa08c, 0xaa99aaaa, "unsupported_raster_mode");
    expect(0xa206, 0x43f, "unsupported_viewport");
    // State.cpp LayerExports: layered targets use bit 18. Bits 21 and
    // 24 are allowed alongside it, but bit 19 selects a viewport array.
    const Word exports = require(0xa207);
    constexpr Word layer = 1u << 18;
    constexpr Word allowed = layer | (1u << 21) | (1u << 24);
    const bool valid_exports = Mesh ? (exports & layer) && !(exports & ~allowed) : !exports;
    if (!valid_exports || require(0xa204) != 0x01080000)
        throw Error{"unsupported_clip_control", at};
    const auto fp = [&](Word reg) -> double { return std::bit_cast<float>(require(reg)); };
    // AnyPS5 State.cpp separates the clamp bounds from viewport Z scale
    // and offset. The checked clip mode disables clamping and depth export
    // is off, so the initial zero clamp interval is also valid.
    const double clamp_max = fp(0xa0b5);
    if (fp(0xa0b4) != 0 || (clamp_max != 1 && clamp_max != 0) ||
        fp(0xa113) != 1 || fp(0xa114) != 0)
        throw Error{"unsupported_viewport", at};
    const double sx = fp(0xa10f), ox = fp(0xa110), sy = fp(0xa111), oy = fp(0xa112);

    expect(0xa080, 0, "unsupported_window_offset");
    expect(0xa08d, 0, "unsupported_window_offset");
    expect(0xa083, 0xffff, "unsupported_clip_rectangles");
    if (require(0xa292) != 2) throw Error{"unsupported_scissor_mode", at};
    Word left = 0, top = 0, right = width, bottom = height;
    // State.cpp intersect: screen, window, generic and viewport 0.
    for (Word reg : {0xa00cu, 0xa081u, 0xa090u, 0xa094u}) {
        const bool screen = reg == 0xa00c;
        const bool optional = reg == 0xa081 || reg == 0xa090;
        const Word tl = optional ? read(reg).value_or(0x80000000u) : require(reg);
        const Word br = optional ? read(reg+1).value_or(0x40004000u) : require(reg+1);
        if (!screen && ((tl & 0x8000u) || (br & 0x80008000u)))
            throw Error{"unsupported_scissor", at};
        left = std::max(left, tl & 0xffffu);
        top = std::max(top, (tl >> 16) & (screen ? 0xffffu : 0x7fffu));
        right = std::min(right, br & 0xffffu);
        bottom = std::min(bottom, br >> 16);
    }
    if (left >= right || top >= bottom) throw Error{"unsupported_scissor", at};
    RasterState raster{ox-sx, oy+sy, 2*sx, -2*sy, left, top, right-left, bottom-top,
                       BlendMode::disabled, draw.indices.count, 0, topology, blend};
    if (strip) {
        if (draw.indices.count < 3 || !generic_draw_range(draw.indices.count,0))
            throw Error{"unsupported_draw",at};
        validate_raster_bounds(raster,width,height,at);
    } else validate_raster(raster, width, height, at, FramePolicy::generic);
    return {raster, mask & channels, bool(mode & 2), bool(mode & 4)};
}
}

inline IndexedRaster indexed_raster(const IndexedDrawStep& draw, Word width, Word height) {
    return indexed_raster_detail::decode<false>(draw,width,height);
}

// Pass both attachments from indexed_dual_targets. That owner checks tiled
// layout, metadata extents, snapshots and aliases. Tie both planes to this
// draw before sharing its viewport, culling and scissor across the pair.
template<class Attachment>
inline std::array<IndexedRaster,2> indexed_dual_raster(
        const IndexedDrawStep& draw, const std::array<Attachment,2>& targets) {
    const auto at = draw.indices.draw_offset;
    const auto require = [&](Word reg) {
        const auto value = register_value(draw.registers,reg);
        if (!value) throw Error{"missing_indexed_register",at,reg,4};
        return *value;
    };
    if (draw.indices.automatic || require(0xa2d5) != 0x02002000)
        throw Error{"unsupported_vertex_routing",at};
    const auto width = targets[0].width, height = targets[0].height;
    for (Word slot=0; slot<2; ++slot) {
        const auto& target = targets[slot];
        const Word stride = 15*slot;
        const auto dims = require(0xa3b0+slot);
        const auto matches = [&](const auto& range, Word low, Word high) {
            const Word hi = require(high+slot);
            return hi <= 255 && range.address && range.bytes &&
                   range.address == ((Address(hi)<<40) | (Address(require(low+stride))<<8));
        };
        if (require(0xa31c+stride) != (slot ? 0x10040730u : 0x10040738u) ||
            dims >> 28 || width != 1+(dims >> 14) || height != 1+(dims & 16383) ||
            target.width != width || target.height != height ||
            !matches(target.color,0xa318,0xa390) || !matches(target.keys,0xa325,0xa3a8))
            throw Error{"invalid_dual_attachment",at};
    }
    const auto first = indexed_raster_detail::decode<false,true>(draw,width,height);
    auto second = first;
    second.raster.blend_equations = decode_blend_equations(require(0xa1e1),at);
    if (first.raster.blend_equations->enabled || second.raster.blend_equations->enabled)
        throw Error{"unsupported_blend",at};
    return {first,second};
}

// Validate the common raster controls. write_mask and blend_equations
// describe slot zero. indexed_mesh_targets validates every MRT separately.
inline IndexedRaster indexed_mesh_raster(const IndexedDrawStep& draw, Word width, Word height) {
    return indexed_raster_detail::decode<true>(draw,width,height);
}
}
