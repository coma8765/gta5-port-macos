#pragma once

#include "gpu/indexed_geometry_pass.hpp"

namespace ps5::gpu {
// Query draws use the existing DB surface as a read-only attachment.
// The queue proves the surrounding event pair, reset and completion.
// Inactive CB descriptors can remain bound after the previous pass.
inline IndexedDepthLayout indexed_query_layout(const IndexedDrawStep& draw) try {
    const auto at = draw.indices.draw_offset;
    const Address query = draw.occlusion_address;
    if (!query || (query & 7)) throw Error{"invalid_indexed_query_address",at,query,264};
    check_resource_range(query,264);
    indexed_raster_detail::validate_triangle_indices(draw.indices);
    auto read = [&](Word reg) { return register_value(draw.registers,0xa000+reg); };
    // CB_TARGET_MASK and CB_SHADER_MASK must both be explicitly disabled,
    // even though the pixel shader still declares a color export.
    if (read(0x8e) != 0 || read(0x8f) != 0 || read(0x1c5) != 4 || read(0x2d5) != 0x02002000)
        throw Error{"unsupported_indexed_query_color",at};
    // Read-only D32, greater-equal, no stencil test, kill or depth export.
    // S8 remains bound. Its bytes and the depth-only HTILE are inputs too.
    const auto d = indexed_depth_layout(draw);
    if (read(0x200) != 0x62 || read(0x203) != 0 || read(0x10) != 0xa0000183 ||
        read(0x11) != 0x20000181 || d.write_depth || d.write_stencil)
        throw Error{"unsupported_indexed_query_depth",at};
    auto aliases_query = [&](Address address, size_t bytes) {
        return address < query+264 && query < address+bytes;
    };
    const auto& p = draw.indices;
    if (aliases_query(p.address,p.bytes)) throw Error{"indexed_query_alias",at,p.address,p.bytes};
    IndexedSnapshotBudget budget;
    for (auto plane : {d.depth,d.stencil,d.htile}) {
        if (!budget.charge(plane.bytes)) throw Error{"indexed_working_set_limit",at};
        if (aliases_query(plane.address,plane.bytes) ||
            (p.address < plane.address+plane.bytes && plane.address < p.address+p.bytes))
            throw Error{"indexed_query_alias",at,plane.address,plane.bytes};
    }
    return d;
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

inline IndexedMrtRaster indexed_query_raster(const IndexedDrawStep& draw) {
    const auto d = indexed_query_layout(draw);
    return indexed_raster_detail::triangle_raster(draw,d.width,d.height);
}

inline IndexedDepthSnapshot indexed_query_depth(const IndexedDrawStep& draw,
                                                  std::span<const Snapshot> memory) try {
    return indexed_geometry_depth({{},indexed_query_layout(draw)},memory);
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

inline bool same_indexed_query_attachment(const IndexedDrawStep& a, const IndexedDrawStep& b) try {
    return IndexedGeometryPass{{},indexed_query_layout(a)} == IndexedGeometryPass{{},indexed_query_layout(b)};
} catch (const Error&) {
    return false;
}
} // namespace ps5::gpu
