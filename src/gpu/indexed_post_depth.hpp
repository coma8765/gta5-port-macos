#pragma once

#include "gpu/indexed_float_planes.hpp"
#include "gpu/indexed_geometry_pass.hpp"
#include "gpu/indexed_raster.hpp"

namespace ps5::gpu {
// AnyPS5 State.cpp decodeDepth/stencilFace. A disabled color slot does
// not suppress the stencil replacement issued by a covered fragment.
inline bool indexed_post_depth_route(const IndexedDrawStep& draw) {
    const auto control = register_value(draw.registers,0xa200);
    const auto info = register_value(draw.registers,0xa31c);
    return !draw.occlusion_address &&
        ((info == 0x10040730 && (control == 0x701 || control == 0x763)) ||
         (info == 0x40730 && (control == 0x16 || control == 0x46)));
}

inline IndexedDepthLayout indexed_post_depth_layout(const IndexedDrawStep& draw) try {
    const auto& p = draw.indices;
    const auto at = p.draw_offset;
    auto get = [&](Word reg) { return register_value(draw.registers,0xa000+reg); };
    if (!indexed_post_depth_route(draw) || get(0x2d5) != 0x02002000 ||
        get(0x203) != 0x10 || get(2) != 0)
        throw Error{"unsupported_post_depth",at};
    const Word control = *get(0x200);
    const bool stencil_only = control == 0x701;
    if (stencil_only) {
        if (!p.automatic || p.base || p.address || p.bytes || p.width || p.first || p.capacity ||
            !p.instances || p.count < 3 || p.count > generic_vertex_budget/p.instances ||
            register_value(draw.registers,0xc242) != Word(PrimitiveTopology::triangle_strip))
            throw Error{"invalid_post_depth_strip",at};
    } else {
        indexed_raster_detail::validate_triangle_indices(p);
        if (!p.count || p.count%3 || p.count > generic_vertex_budget/p.instances ||
            register_value(draw.registers,0xc242) != Word(PrimitiveTopology::triangle_list))
            throw Error{"unsupported_topology",at};
    }

    const auto d = indexed_depth_layout(draw);
    TiledSurface color{};
    BufferRange keys{};
    if (stencil_only || control == 0x763) {
        const auto mask = get(0x10c);
        if (get(0x10) != 0xa0000183 || get(0x11) != 0x20000181 ||
            !d.depth_only_keys || d.write_depth || !d.write_stencil ||
            (stencil_only ? (get(0x10b) != 0x333 || mask != 0x01ffff00) :
                (get(0x10b) != 0x30 || (mask != 0x01f0ff00 && mask != 0x01f0ff80))))
            throw Error{"unsupported_post_stencil",at};
        const auto target = float_dcc_target_from_cx(get);
        color = target.color;
        keys = {target.key_address,target.key_bytes};
    } else {
        if (get(0x10) != 0x80000181 || get(0x11) != 0x20000180 ||
            !d.write_depth || d.stencil.bytes || d.htile.bytes)
            throw Error{"unsupported_post_depth",at};
        color = indexed_plain_float_target(get);
    }
    if (color.width != d.width || color.height != d.height)
        throw Error{"indexed_geometry_dimensions",at};
    IndexedSnapshotBudget budget;
    if (!budget.charge(color.size) || !budget.charge(keys.bytes))
        throw Error{"indexed_working_set_limit",at};
    auto overlap = [](BufferRange a, BufferRange b) {
        return a.bytes && b.bytes && a.address < b.address+b.bytes && b.address < a.address+a.bytes;
    };
    const BufferRange index{p.address,p.bytes}, pixels{color.address,color.size};
    if (overlap(index,pixels) || overlap(index,keys)) throw Error{"indexed_index_alias",at};
    for (auto plane : {d.depth,d.stencil,d.htile}) {
        if (!budget.charge(plane.bytes)) throw Error{"indexed_working_set_limit",at};
        if (overlap(index,plane)) throw Error{"indexed_index_alias",at,plane.address,plane.bytes};
        if (overlap(plane,pixels) || overlap(plane,keys))
            throw Error{"indexed_geometry_alias",at,plane.address,plane.bytes};
    }
    (void)indexed_raster_detail::decode<false,false,true>(draw,d.width,d.height);
    return d;
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

inline IndexedDepthSnapshot indexed_post_depth_snapshot(const IndexedDrawStep& draw,
                                                        std::span<const Snapshot> memory) try {
    return indexed_geometry_depth({{},indexed_post_depth_layout(draw)},memory);
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

inline IndexedRaster indexed_post_depth_raster(const IndexedDrawStep& draw, Word width, Word height) {
    const auto d = indexed_post_depth_layout(draw);
    if (d.width != width || d.height != height)
        throw Error{"indexed_geometry_dimensions",draw.indices.draw_offset};
    return indexed_raster_detail::decode<false,false,true>(draw,width,height);
}

// An expanded depth-only HTILE can remain sampled while the stencil
// plane changes. A partial snapshot cannot establish plane identity.
inline bool indexed_post_depth_readable(const IndexedDepthLayout& d, const Snapshot& r) {
    return d.depth_only_keys && !d.write_depth && d.write_stencil &&
           r.address == d.depth.address && r.data.size() == d.depth.bytes;
}

// D32/S8 writes S8 only and has depth-only HTILE. D16 has no metadata.
inline std::vector<BufferRange> indexed_post_depth_writes(const IndexedDrawStep& draw) {
    const auto d = indexed_post_depth_layout(draw);
    return {d.write_depth ? d.depth : d.stencil};
}
}
