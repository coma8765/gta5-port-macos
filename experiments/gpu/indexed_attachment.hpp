#pragma once

#include "gpu/dcc.hpp"
#include "gpu/indexed_float_planes.hpp"
#include "gpu/indexed_geometry_pass.hpp"
#include "gpu/indexed_post_depth.hpp"
#include "gpu/indexed_query.hpp"
#include "gpu/indexed_surface.hpp"
#include "gpu/indexed_mesh_targets.hpp"
#include "gpu/linear_color.hpp"
#include "gpu/submission.hpp"

namespace ps5::gpu {
struct IndexedAttachment {
    BufferRange color, keys;
    Word width, height;
    bool linear_rg16;
    bool packed_mip{};
    size_t rgba16_keys{}; // Active float keys, excluding captured page padding.
    bool linear_r8{};
    bool tiled_plain{};
};

// Derive one color slot's output footprint without reading guest pixels.
// The caller still checks ownership and aliases with the entire submission.
inline IndexedAttachment indexed_attachment(const IndexedDrawStep& draw,
                                            std::span<const Snapshot> memory = {}, Word slot = 0) try {
    const auto& indices = draw.indices;
    if (slot >= 8) throw Error{"invalid_indexed_target_slot",indices.draw_offset};
    auto get = [&](Word reg) { return register_value(draw.registers, 0xa000 + reg); };
    const auto info = get(0x31c + slot*15);
    IndexedAttachment out{};
    if (info == 0x40730 || info == 0x40738 || (info == 0x8828 && get(0x3b8+slot)==0x4dc6c000)) {
        const auto layout = info == 0x8828 ? indexed_tiled_bgra_target_from_cx(get,slot).color
                                          : indexed_plain_float_target(get,slot);
        out = {{layout.address,layout.size},{},layout.width,layout.height,false};
        out.tiled_plain = true;
    } else if (info == 0x10008004 || info == 0x10008014 || info == 0x10008828 || info == 0x10008e28) {
        const auto planes = dcc_capture_ranges(get,slot);
        const auto dims = *get(0x3b0+slot);
        out = {{planes.address,planes.bytes},{planes.key_address,planes.key_bytes},
               1 + (dims >> 14),1 + (dims & 16383),false,false,planes.key_bytes};
    } else if (info == 0x8004) {
        const auto layout = linear_r8_target_from_cx(get,slot);
        out = {{layout.address, layout.bytes}, {}, layout.width, layout.height, false};
        out.linear_r8 = true;
    } else if (info == 0x40714 || info == 0x8828) {
        const bool rg16 = info == 0x40714;
        const auto layout = rg16 ? linear_rg16_target_from_cx(get,slot) : linear_bgra_target_from_cx(get,slot);
        out = {{layout.address, layout.bytes}, {}, layout.width, layout.height, rg16};
    } else if (info == 0x10040718) {
        const auto dims = get(0x3b0 + slot);
        if (dims && !(*dims >> 28)) {
            const auto planes = indexed_rgb11_target_ranges(get,slot);
            out = {{planes.address,planes.bytes},{planes.key_address,planes.key_bytes},
                   1 + (*dims >> 14),1 + (*dims & 16383),false,false,planes.key_bytes};
        } else {
            const auto planes = dcc_capture_ranges(get,slot);
            out = {{planes.address,planes.bytes},{planes.key_address,planes.key_bytes},256,256,false,true};
        }
    } else if (info == 0x10040730 || info == 0x10040738) {
        const auto layout = float_dcc_target_from_cx(get,slot);
        const auto extent = memory.empty() ? layout.key_bytes : float_dcc_key_extent(layout,memory);
        out = {{layout.color.address,layout.color.size},{layout.key_address,extent},
               layout.color.width,layout.color.height,false,false,layout.key_bytes};
    } else {
        // DccLayout checks the color and metadata extents, including overlap.
        const auto layout = dcc_target_layout_from_cx(get,slot);
        out = {{layout.address, layout.bytes}, {layout.key_address, layout.key_bytes},
               layout.width, layout.height, false};
    }
    if (indices.automatic) {
        if (indices.address || indices.bytes || indices.width || indices.base || indices.first ||
            indices.capacity || !indices.count || !indices.instances)
            throw Error{"invalid_index_extent",indices.draw_offset};
        return out;
    }
    if (!indices.address) throw Error{"invalid_index_extent",indices.draw_offset};
    check_resource_range(indices.address, indices.bytes);
    for (auto range : {out.color, out.keys}) {
        if (!range.bytes) continue;
        if (range.address < indices.address + indices.bytes && indices.address < range.address + range.bytes)
            throw Error{"indexed_index_alias",indices.draw_offset,range.address,range.bytes};
    }
    return out;
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

inline bool indexed_dual_route(const IndexedDrawStep& draw) {
    // CB_TARGET_MASK controls writes. A fragment shader may export to a
    // disabled slot. Route even partial slot-1 writes to strict pair validation.
    const auto mask = register_value(draw.registers,0xa08e);
    return !indexed_mesh_route(draw) && mask && (*mask & 0xf0);
}

// Only the queue owner can authorize a registered scanout. Do not
// recognize its tiled BGRA+CMASK layout as an ordinary offscreen target.
inline IndexedAttachment indexed_display_attachment(const IndexedDrawStep& draw, Address selected) {
    const auto& idx = draw.indices;
    auto get = [&](Word reg) { return register_value(draw.registers,0xa000+reg); };
    if (!selected || idx.automatic || !idx.address || !idx.bytes || draw.occlusion_address ||
        indexed_mesh_route(draw) || indexed_geometry_route(draw) || indexed_dual_route(draw) ||
        get(0x31c)!=0xa828u)
        throw Error{"invalid_indexed_display_draw",idx.draw_offset};
    const auto layout = indexed_tiled_bgra_target_from_cx(get);
    if (layout.color.address != selected || !layout.cmask_bytes)
        throw Error{"indexed_display_mismatch",idx.draw_offset};
    return {{selected,layout.color.size},{layout.cmask,layout.cmask_bytes},
            layout.color.width,layout.color.height,false};
}

// Only for a display already authorized by the queue owner. The ordinary
// offscreen attachment predicate deliberately does not admit this route.
inline bool same_indexed_display_attachment(const IndexedDrawStep& a, const IndexedDrawStep& b) {
    try {
        const auto target = indexed_tiled_bgra_target_from_cx([&](Word reg) {
            return register_value(a.registers,0xa000+reg);
        });
        const auto left = indexed_display_attachment(a,target.color.address);
        const auto right = indexed_display_attachment(b,target.color.address);
        return left.width==right.width && left.height==right.height &&
               left.keys.address==right.keys.address && left.keys.bytes==right.keys.bytes;
    } catch (const Error&) {
        return false;
    }
}

// The post-wait dispatch initializes one 32-bit word per invocation,
// using the entire selected CMASK as a single direct V#.
inline std::array<Word,4> indexed_cmask_descriptor(const GridStep& grid, BufferRange keys) {
    auto get = [&](Word reg) { return register_value(grid.registers,0x2e00+reg); };
    const auto users = get(0x13);
    if (!users || (*users & 1) || ((*users>>1)&31)!=4 ||
        !keys.bytes || grid.control!=0x41 || grid.y!=1 || grid.z!=1 ||
        uint64_t(grid.x)*64*4 != keys.bytes || get(7)!=64 || get(8)!=1 || get(9)!=1)
        throw Error{"invalid_indexed_cmask_grid",grid.offset};
    const std::array<Word,4> expected{Word(keys.address),Word(keys.address>>32) | (4u<<16),
                                      Word(keys.bytes/4),0x14204};
    for (Word i=0; i<4; ++i)
        if (get(0x40+i)!=expected[i]) throw Error{"invalid_indexed_cmask_grid",grid.offset};
    return expected;
}

using IndexedDualTargets = std::array<IndexedAttachment,2>;

// A 32_ABGR export and an FP16_ABGR export in one 2D render pass.
inline IndexedDualTargets indexed_dual_layout(const IndexedDrawStep& draw,
                                              std::span<const Snapshot> memory = {}) {
    const auto at = draw.indices.draw_offset;
    auto get = [&](Word reg) { return register_value(draw.registers,0xa000 + reg); };
    if (indexed_mesh_route(draw) || get(0x8e) != 0xff || get(0x8f) != 0xff ||
        get(0x1c5) != 0x49 || get(0x31c) != 0x10040738 || get(0x32b) != 0x10040730)
        throw Error{"unsupported_dual_targets",at};
    IndexedDualTargets result{indexed_attachment(draw,memory,0),indexed_attachment(draw,memory,1)};
    const auto& [a,b] = result;
    if (a.width != b.width || a.height != b.height)
        throw Error{"dual_target_dimensions",at};
    for (auto first : {a.color,a.keys})
        for (auto second : {b.color,b.keys})
            if (first.address < second.address+second.bytes && second.address < first.address+first.bytes)
                throw Error{"dual_target_alias",at,second.address,second.bytes};
    return result;
}

inline IndexedDualTargets indexed_dual_targets(const IndexedDrawStep& draw,
                                               std::span<const Snapshot> memory) try {
    auto targets = indexed_dual_layout(draw,memory);
    for (const auto& target : targets)
        for (auto plane : {target.color,target.keys}) {
            resource_range(plane.address,plane.bytes,memory);
            const auto it = std::ranges::find(memory,plane.address,&Snapshot::address);
            if (it == memory.end() || it->data.size() != plane.bytes)
                throw Error{"invalid_dual_snapshot",0,plane.address,plane.bytes};
        }
    return targets;
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

// Layered draws may vary per-slot blending inside the same pass, but
// neither their complete volume geometry nor any plane may change.
// A stencil toggle ends a Metal encoder, but ordered attachment loads
// may continue on the same planes. This grants no shader visibility.
inline bool indexed_stencil_continuation(const IndexedDrawStep& a, const IndexedDrawStep& b) try {
    if (a.occlusion_address || b.occlusion_address || a.indices.automatic || b.indices.automatic)
        return false;
    const bool post = indexed_post_depth_route(a);
    if (post == indexed_post_depth_route(b)) return false;
    const auto& plain = post ? b : a;
    if (register_value(plain.registers,0xa200) != 0 ||
        register_value(plain.registers,0xa31c) != 0x10040730 ||
        register_value(plain.registers,0xa2d5) != 0x02002000 ||
        register_value(plain.registers,0xa08e).value_or(~0u) > 15) return false;
    const auto same = [&](Word reg) {
        return register_value(a.registers,reg)==register_value(b.registers,reg);
    };
    for (Word reg=0xa000; reg<0xa020; ++reg) if (!same(reg)) return false;
    for (Word reg=0xa318; reg<0xa32c; ++reg) if (!same(reg)) return false;
    const auto db = indexed_post_depth_layout(post ? a : b);
    const auto x = indexed_attachment(a), y = indexed_attachment(b);
    return db.write_stencil && !db.write_depth && db.depth_only_keys &&
           x.width == y.width && x.height == y.height &&
           x.color.address == y.color.address && x.color.bytes == y.color.bytes &&
           x.keys.address == y.keys.address && x.keys.bytes == y.keys.bytes;
} catch (const Error&) {
    return false;
}

inline bool same_indexed_attachment(const IndexedDrawStep& a, const IndexedDrawStep& b) {
    try {
        if (a.occlusion_address || b.occlusion_address)
            return a.occlusion_address && b.occlusion_address && same_indexed_query_attachment(a,b);
        if (indexed_geometry_route(a) || indexed_geometry_route(b))
            return indexed_geometry_route(a) && indexed_geometry_route(b) &&
                   indexed_geometry_layout(a) == indexed_geometry_layout(b);
        if (indexed_mesh_route(a) || indexed_mesh_route(b)) {
            if (!indexed_mesh_route(a) || !indexed_mesh_route(b)) return false;
            const auto x = indexed_mesh_layout(a), y = indexed_mesh_layout(b);
            if (x.width != y.width || x.height != y.height || x.depth != y.depth || x.packed != y.packed ||
                x.targets.size() != y.targets.size()) return false;
            for (size_t i=0; i<x.targets.size(); ++i)
                if (x.targets[i].color.address != y.targets[i].color.address ||
                    x.targets[i].keys.address != y.targets[i].keys.address) return false;
            return true;
        }
        if (indexed_dual_route(a) || indexed_dual_route(b)) {
            const auto x = indexed_dual_layout(a), y = indexed_dual_layout(b);
            for (size_t i=0; i<x.size(); ++i)
                if (x[i].width != y[i].width || x[i].height != y[i].height ||
                    x[i].color.address != y[i].color.address || x[i].keys.address != y[i].keys.address)
                    return false;
            return true;
        }
        const auto left = indexed_attachment(a);
        if (indexed_post_depth_route(a) || indexed_post_depth_route(b)) {
            if (!indexed_post_depth_route(a) || !indexed_post_depth_route(b)) return false;
            const auto right = indexed_attachment(b);
            const IndexedGeometryPass pa{{},indexed_post_depth_layout(a)};
            const IndexedGeometryPass pb{{},indexed_post_depth_layout(b)};
            return pa == pb && left.color.address == right.color.address &&
                   left.keys.address == right.keys.address &&
                   left.color.bytes == right.color.bytes &&
                   // Blend/write masks and depth comparisons are set per
                   // draw. Only a zero mask changes the writeback planes.
                   bool(register_value(a.registers,0xa08e).value_or(0)) ==
                   bool(register_value(b.registers,0xa08e).value_or(0));
        }
        if (!left.linear_rg16) return false;
        const auto right = indexed_attachment(b);
        return right.linear_rg16 && left.color.address == right.color.address &&
               left.color.bytes == right.color.bytes &&
               left.width == right.width && left.height == right.height;
    } catch (const Error&) {
        return false;
    }
}
}
