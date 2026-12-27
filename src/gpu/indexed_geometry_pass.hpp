#pragma once

#include "gpu/indexed_depth.hpp"
#include "gpu/indexed_mrt.hpp"

#include <optional>

namespace ps5::gpu {
// Mesh uses automatic draws. Keep the existing depth-free two-slot path
// separate, including its key-page padding rules.
inline bool indexed_geometry_route(const IndexedDrawStep& draw) {
    const auto mask = register_value(draw.registers,0xa08e).value_or(0);
    return !draw.indices.automatic &&
           (mask > 0xff || (mask == 0xff && (register_value(draw.registers,0xa200).value_or(0) & 3)));
}

struct IndexedGeometryPass {
    IndexedMrtTargets colors;
    IndexedDepthLayout depth;
    // The queue proves an acquired fill with no intervening writes.
    // It describes the incoming content, not attachment identity.
    std::optional<BufferRange> current_fill{};

    // Keep the CB layout logical for raster comparisons. Only an ordered
    // compute producer may establish a wider physical key allocation.
    std::vector<BufferRange> padded_keys{};
    BufferRange key_plane(const IndexedMrtTarget& target) const {
        const auto it = std::ranges::find(padded_keys,target.keys.address,&BufferRange::address);
        return it == padded_keys.end() ? target.keys : *it;
    }

    void check_key_indices(const IndexedPacket& p) const {
        for (auto r : padded_keys)
            if (r.address < p.address+p.bytes && p.address < r.address+r.bytes)
                throw Error{"indexed_index_alias",p.draw_offset,r.address,r.bytes};
    }

    std::vector<BufferRange> writes() const {
        std::vector<BufferRange> result;
        for (const auto& target : colors.targets) {
            result.push_back(target.color);
            result.push_back(key_plane(target));
        }
        if (depth.write_depth) result.push_back(depth.depth);
        if (depth.write_stencil) result.push_back(depth.stencil);
        if (depth.htile.bytes && (depth.write_depth || (depth.write_stencil && depth.stencil_keys)))
            result.push_back(depth.htile);
        return result;
    }

    bool operator==(const IndexedGeometryPass& other) const {
        const auto& a = depth;
        const auto& b = other.depth;
        auto same = [](BufferRange x, BufferRange y) { return x.address == y.address && x.bytes == y.bytes; };
        return colors == other.colors && a.width == b.width && a.height == b.height &&
               a.element == b.element && same(a.depth,b.depth) && same(a.stencil,b.stencil) &&
               same(a.htile,b.htile) && a.stencil_keys == b.stencil_keys &&
               a.write_depth == b.write_depth && a.write_stencil == b.write_stencil &&
               a.clear_bits == b.clear_bits && a.clear_stencil == b.clear_stencil;
    }
};

inline IndexedGeometryPass indexed_geometry_layout(const IndexedDrawStep& draw) {
    const auto at = draw.indices.draw_offset;
    if (!indexed_geometry_route(draw) || !(register_value(draw.registers,0xa200).value_or(0) & 3))
        throw Error{"unsupported_indexed_geometry",at};
    IndexedGeometryPass pass{indexed_mrt_layout(draw),indexed_depth_layout(draw)};
    const auto& depth = pass.depth;
    if (pass.colors.width != depth.width || pass.colors.height != depth.height)
        throw Error{"indexed_geometry_dimensions",at};
    // Count all reads, including read-only DB attachments. The CB and DB
    // decoders separately check their own internal aliases.
    IndexedSnapshotBudget budget;
    for (const auto& t : pass.colors.targets)
        if (!budget.charge(t.color.bytes) || !budget.charge(t.keys.bytes))
            throw Error{"indexed_working_set_limit",at};
    for (auto plane : {depth.depth, depth.stencil, depth.htile}) {
        if (!plane.bytes) continue;
        if (!budget.charge(plane.bytes)) throw Error{"indexed_working_set_limit",at};
        auto overlaps = [&](BufferRange r) {
            return plane.address < r.address+r.bytes && r.address < plane.address+plane.bytes;
        };
        if (overlaps({draw.indices.address,draw.indices.bytes}))
            throw Error{"indexed_index_alias",at,plane.address,plane.bytes};
        for (const auto& t : pass.colors.targets)
            if (overlaps(t.color) || overlaps(t.keys))
                throw Error{"indexed_geometry_alias",at,plane.address,plane.bytes};
    }
    return pass;
}

inline IndexedDepthSnapshot indexed_geometry_depth(const IndexedGeometryPass& pass,
                                                    std::span<const Snapshot> memory) {
    auto exact = [&](BufferRange plane) -> std::span<const uint8_t> {
        if (!plane.bytes) return {};
        const auto bytes = resource_range(plane.address,plane.bytes,memory);
        const auto it = std::ranges::find(memory,plane.address,&Snapshot::address);
        if (it == memory.end() || it->data.size() != plane.bytes)
            throw Error{"invalid_indexed_depth_snapshot",0,plane.address,plane.bytes};
        return bytes;
    };
    const auto& d = pass.depth;
    // Bytes alone cannot establish a prior fast clear.
    IndexedDepthSnapshot src{exact(d.depth),exact(d.stencil),exact(d.htile),false};
    if (pass.current_fill) {
        const auto fill = *pass.current_fill;
        if (!fill.address || !fill.bytes || fill.address != d.htile.address || fill.bytes != d.htile.bytes ||
            d.element != 4 || !d.write_depth || !d.depth_only_keys || d.stencil_keys || d.clear_bits ||
            !std::ranges::all_of(src.htile, [](uint8_t b) { return b == 0; }))
            throw Error{"invalid_indexed_geometry_fill",0,fill.address,fill.bytes};
        src.current_fill = true;
    }
    indexed_depth_detail::validate(d,src);
    return src;
}

inline IndexedGeometryPass indexed_geometry_pass(const IndexedDrawStep& draw,
                                                  std::span<const Snapshot> memory,
                                                  std::optional<BufferRange> current_fill = {},
                                                  std::span<const BufferRange> acquired_buffers = {}) try {
    auto pass = indexed_geometry_layout(draw);
    pass.current_fill = current_fill;
    // Narrow only the view used to validate active compression codes.
    // All alias checks, budgets and writeback use full extents.
    std::vector<Snapshot> logical;
    const auto at = draw.indices.draw_offset;
    for (Word slot=0; slot<pass.colors.targets.size(); ++slot) {
        const auto& t = pass.colors.targets[slot];
        if (t.format != IndexedMrtFormat::rgba16_float) continue;
        const auto key = std::ranges::find(memory,t.keys.address,&Snapshot::address);
        if (key == memory.end() || key->data.size() <= t.keys.bytes) continue;
        const auto producer = std::ranges::find(acquired_buffers,t.keys.address,&BufferRange::address);
        if (producer == acquired_buffers.end() || producer->bytes != key->data.size())
            throw Error{"invalid_mrt_snapshot",at,t.keys.address,t.keys.bytes};
        const auto target = rgba16_dcc_target_from_cx([&](Word r) {
            return register_value(draw.registers,0xa000+r);
        },slot);
        validate_float_dcc_key_backing(target,memory,*producer,at);
        pass.padded_keys.push_back(*producer);
        if (logical.empty()) logical.assign(memory.begin(),memory.end());
        logical[key-memory.begin()].data = key->data.first(t.keys.bytes);
    }
    if (!logical.empty()) {
        pass.check_key_indices(draw.indices);
        IndexedSnapshotBudget budget;
        auto charge = [&](BufferRange plane) {
            if (!budget.charge(plane.bytes)) throw Error{"indexed_working_set_limit",at};
            for (auto key : pass.padded_keys)
                if (plane.bytes && plane.address != key.address &&
                    plane.address < key.address+key.bytes && key.address < plane.address+plane.bytes)
                    throw Error{"indexed_geometry_alias",at,key.address,key.bytes};
        };
        for (const auto& t : pass.colors.targets) {
            charge(t.color);
            charge(pass.key_plane(t));
        }
        for (auto db : {pass.depth.depth,pass.depth.stencil,pass.depth.htile}) charge(db);
    }
    (void)indexed_mrt_targets(draw,logical.empty() ? memory : std::span<const Snapshot>(logical));
    (void)indexed_mrt_raster(draw,pass.colors);
    (void)indexed_geometry_depth(pass,memory);
    return pass;
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

// Require one full replacement of every writable plane and no other
// writes. DCC must be expanded. HTILE must preserve any unwritten aspect.
inline void validate_indexed_geometry_planes(const IndexedGeometryPass& pass, std::span<const Snapshot> memory,
                                               std::span<const Resource> outputs, size_t at) {
    const auto writes = pass.writes();
    const auto& d = pass.depth;
    for (auto plane : writes) {
        const auto it = std::ranges::find(outputs,plane.address,&Resource::address);
        if (it == outputs.end() || it->bytes.size() != plane.bytes)
            throw Error{"invalid_geometry_outputs",at,plane.address,plane.bytes};
        for (const auto& t : pass.colors.targets)
            if (plane.address == t.keys.address) {
                const auto keys = std::span(it->bytes);
                if (!std::ranges::all_of(keys.first(t.keys.bytes),[](auto b) { return b == 0xff; }) ||
                    (plane.bytes > t.keys.bytes && !std::ranges::equal(keys.subspan(t.keys.bytes),
                        resource_range(plane.address,plane.bytes,memory).subspan(t.keys.bytes))))
                    throw Error{"invalid_geometry_keys",at,plane.address,plane.bytes};
            }
        if (plane.address == d.htile.address) {
            const auto prior = resource_range(plane.address,plane.bytes,memory);
            for (size_t i=0; i<plane.bytes; i+=4) {
                Word before, after;
                std::memcpy(&before,prior.data()+i,4);
                std::memcpy(&after,it->bytes.data()+i,4);
                if (d.write_depth) before = d.stencil_keys ? (before & 0x3f0u) | 0xfffff00fu : 0xfffc000fu;
                if (d.write_stencil && d.stencil_keys) before |= 0x3f0;
                if (before != after) throw Error{"invalid_geometry_htile",at,plane.address+i,4};
            }
        }
    }
}

inline void validate_indexed_geometry_outputs(const IndexedGeometryPass& pass, std::span<const Snapshot> memory,
                                               std::span<const Resource> outputs, size_t at) {
    if (outputs.size() != pass.writes().size()) throw Error{"invalid_geometry_outputs",at};
    validate_indexed_geometry_planes(pass,memory,outputs,at);
}
}
