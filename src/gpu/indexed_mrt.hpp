#pragma once

#include "gpu/dcc.hpp"
#include "gpu/indexed_limits.hpp"
#include "gpu/raster.hpp"
#include "gpu/submission.hpp"

namespace ps5::gpu {
// The 32-bit formats share tile geometry, not numeric or channel semantics.
enum class IndexedMrtFormat : Word {
    rgba16_float = 0x10040730, rgba32_float = 0x10040738, rgb10a2_unorm = 0x10008024,
    bgra8_unorm = 0x10008828, bgra8_srgb = 0x10008e28, rg16_unorm = 0x10008014
};

struct IndexedMrtTarget {
    BufferRange color, keys;
    IndexedMrtFormat format;
    Word write_mask;
    bool operator==(const IndexedMrtTarget& b) const {
        return color.address == b.color.address && color.bytes == b.color.bytes &&
               keys.address == b.keys.address && keys.bytes == b.keys.bytes &&
               format == b.format && write_mask == b.write_mask;
    }
};

struct IndexedMrtTargets {
    Word width{}, height{};
    std::vector<IndexedMrtTarget> targets; // Dense, in CB slot order.
    bool operator==(const IndexedMrtTargets&) const = default;
};

struct IndexedMrtRaster {
    RasterState raster;
    bool cull_front, cull_back, front_clockwise;
};

namespace indexed_raster_detail {
inline void validate_triangle_indices(const IndexedPacket& p) {
    const auto at = p.draw_offset;
    if (p.automatic || !p.instances || !p.base || (p.width != 2 && p.width != 4) ||
        p.base % p.width || p.first > p.capacity || p.count > p.capacity-p.first ||
        p.bytes != Address(p.count)*p.width || p.address != p.base+Address(p.first)*p.width)
        throw Error{"invalid_index_extent",at};
    check_resource_range(p.base,Address(p.capacity)*p.width);
    check_resource_range(p.address,p.bytes);
}
} // namespace indexed_raster_detail

// AnyPS5 State.cpp ColorWriteMask. Restrict to full exports and stores,
// one non-layered mip per slot. DB state and depth aliases require a
// separate proof on the same draw before execution.
inline IndexedMrtTargets indexed_mrt_layout(const IndexedDrawStep& draw) try {
    const auto& p = draw.indices;
    const auto at = p.draw_offset;
    auto get = [&](Word reg) { return register_value(draw.registers,0xa000+reg); };
    auto require = [&](Word reg) {
        auto value = get(reg);
        if (!value) throw Error{"missing_indexed_register",at,0xa000+reg,4};
        return *value;
    };
    indexed_raster_detail::validate_triangle_indices(p);
    if (require(0x2d5) != 0x02002000) throw Error{"unsupported_vertex_routing",at};
    Word mask = require(0x8e), exports = require(0x1c5);
    if (mask < 0xff || require(0x8f) != mask) throw Error{"unsupported_mrt_mask",at};
    if (get(0x202).value_or(0xcc0010) != 0xcc0010) throw Error{"unsupported_color_control",at};

    IndexedMrtTargets result;
    IndexedSnapshotBudget budget;
    for (Word slot=0; mask; ++slot, mask >>= 4, exports >>= 4) {
        const Word stride = slot*15;
        if ((mask & 15) != 15) throw Error{"unsupported_mrt_mask",at};
        const auto format = static_cast<IndexedMrtFormat>(require(0x31c+stride));
        // dcc_capture_ranges validates the supported R64KBX info words,
        // dimensions, view, extensions, address space and intra-slot aliases.
        const auto r = dcc_capture_ranges(get,slot);
        if (format != IndexedMrtFormat::rgba16_float && format != IndexedMrtFormat::rgba32_float &&
            format != IndexedMrtFormat::rgb10a2_unorm && format != IndexedMrtFormat::bgra8_unorm &&
            format != IndexedMrtFormat::bgra8_srgb && format != IndexedMrtFormat::rg16_unorm)
            throw Error{"unsupported_mrt_format",at};
        const bool rg = format == IndexedMrtFormat::rg16_unorm;
        const Word expected = rg ? 5 : format == IndexedMrtFormat::rgba32_float ? 9 : 4;
        if ((exports & 15) != expected) throw Error{"unsupported_mrt_export",at};
        if (decode_blend_equations(require(0x1e0+slot),at).enabled)
            throw Error{"unsupported_blend",at};
        if (r.key_address % 4096 || require(0x323+stride) || require(0x324+stride) ||
            get(0x31f+stride).value_or(0) || get(0x321+stride).value_or(0) ||
            get(0x398+slot).value_or(0) || get(0x3a0+slot).value_or(0))
            throw Error{"unsupported_mrt_metadata",at};
        const Word dims = require(0x3b0+slot);
        const Word width = 1+(dims>>14), height = 1+(dims&16383);
        if (slot && (width != result.width || height != result.height))
            throw Error{"mrt_target_dimensions",at};
        result.width = width;
        result.height = height;
        IndexedMrtTarget target{{r.address,r.bytes},{r.key_address,r.key_bytes},format,rg ? 3u : 15u};
        for (auto plane : {target.color,target.keys}) {
            if (!budget.charge(plane.bytes)) throw Error{"indexed_working_set_limit",at};
            auto overlaps = [&](BufferRange b) {
                return plane.address < b.address+b.bytes && b.address < plane.address+plane.bytes;
            };
            if (overlaps({p.address,p.bytes})) throw Error{"indexed_index_alias",at,plane.address,plane.bytes};
            for (const auto& other : result.targets)
                if (overlaps(other.color) || overlaps(other.keys))
                    throw Error{"mrt_target_alias",at,plane.address,plane.bytes};
        }
        result.targets.push_back(target);
    }
    if (exports) throw Error{"unsupported_mrt_export",at};
    return result;
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

// Require exact snapshots. Accept uniform constant clears and uncompressed
// planes only. ClearSingle, register clears and mixed blocks need a loader.
inline IndexedMrtTargets indexed_mrt_targets(const IndexedDrawStep& draw,
                                              std::span<const Snapshot> memory) try {
    auto result = indexed_mrt_layout(draw);
    for (const auto& target : result.targets) {
        for (auto plane : {target.color,target.keys}) {
            const auto bytes = resource_range(plane.address,plane.bytes,memory);
            const auto it = std::ranges::find(memory,plane.address,&Snapshot::address);
            if (it == memory.end() || it->data.size() != plane.bytes)
                throw Error{"invalid_mrt_snapshot",0,plane.address,plane.bytes};
            if (plane.address == target.keys.address) {
                const auto code = bytes.front();
                if ((code != 0xff && (code & 63)) ||
                    !std::ranges::all_of(bytes,[code](auto b) { return b == code; }))
                    throw Error{"unsupported_mrt_keys",0,plane.address,plane.bytes};
            }
        }
    }
    return result;
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

// Common triangle raster only. Never substitute disabled depth for DB state.
namespace indexed_raster_detail {
inline IndexedMrtRaster triangle_raster(const IndexedDrawStep& draw, Word width, Word height) {
    const auto at = draw.indices.draw_offset;
    auto read = [&](Word reg) { return register_value(draw.registers,reg); };
    auto require = [&](Word reg) {
        auto value = read(reg);
        if (!value) throw Error{"missing_indexed_register",at,reg,4};
        return *value;
    };
    if (require(0xc242) != Word(PrimitiveTopology::triangle_list)) throw Error{"unsupported_topology",at};
    if (require(0xa2f8) || read(0xa30e).value_or(UINT32_MAX) != UINT32_MAX ||
        read(0xa30f).value_or(UINT32_MAX) != UINT32_MAX)
        throw Error{"unsupported_multisampling",at};
    const Word mode = require(0xa205);
    if ((mode & ~7u) != 0x240 || (mode & 3) == 3 || read(0xa2f9).value_or(0x2d) != 0x2d ||
        read(0xa08c).value_or(0xaa99aaaa) != 0xaa99aaaa)
        throw Error{"unsupported_raster_mode",at};
    if (require(0xa207) || require(0xa204) != 0x01080000)
        throw Error{"unsupported_clip_control",at};
    auto fp = [&](Word reg) -> double { return std::bit_cast<float>(require(reg)); };
    if (read(0xa206).value_or(0x43f) != 0x43f || fp(0xa0b4) != 0 || fp(0xa0b5) != 1 ||
        fp(0xa113) != 1 || fp(0xa114) != 0)
        throw Error{"unsupported_viewport",at};
    const double sx = fp(0xa10f), sy = fp(0xa111);
    if (read(0xa080).value_or(0) || read(0xa08d).value_or(0) ||
        read(0xa083).value_or(0xffff) != 0xffff || require(0xa292) != 2)
        throw Error{"unsupported_scissor_mode",at};
    Word left=0, top=0, right=width, bottom=height;
    for (Word reg : {0xa00cu,0xa081u,0xa090u,0xa094u}) {
        const bool screen = reg == 0xa00c;
        const bool optional = reg == 0xa081 || reg == 0xa090;
        const Word tl = optional ? read(reg).value_or(0x80000000u) : require(reg);
        const Word br = optional ? read(reg+1).value_or(0x40004000u) : require(reg+1);
        if (!screen && ((tl & 0x8000) || (br & 0x80008000))) throw Error{"unsupported_scissor",at};
        left = std::max(left,tl & 65535u);
        top = std::max(top,(tl>>16) & (screen ? 65535u : 32767u));
        right = std::min(right,br & 65535u);
        bottom = std::min(bottom,br>>16);
    }
    if (left >= right || top >= bottom) throw Error{"unsupported_scissor",at};
    RasterState raster{fp(0xa110)-sx,fp(0xa112)+sy,2*sx,-2*sy,left,top,right-left,bottom-top,
                       BlendMode::disabled,draw.indices.count,0,PrimitiveTopology::triangle_list,BlendEquations{}};
    validate_raster(raster,width,height,at,FramePolicy::generic);
    return {raster,bool(mode&1),bool(mode&2),bool(mode&4)};
}
} // namespace indexed_raster_detail

inline IndexedMrtRaster indexed_mrt_raster(const IndexedDrawStep& draw, const IndexedMrtTargets& targets) {
    const auto at = draw.indices.draw_offset;
    if (indexed_mrt_layout(draw) != targets) throw Error{"invalid_mrt_attachment",at};
    return indexed_raster_detail::triangle_raster(draw,targets.width,targets.height);
}
}
