#pragma once

#include "gpu/dcc.hpp"
#include "gpu/indexed_mesh.hpp"
#include "gpu/indexed_sampled_volume.hpp"
#include "gpu/indexed_packed_volume.hpp"
#include "gpu/raster.hpp"
#include "gpu/submission.hpp"

namespace ps5::gpu {
struct IndexedMeshTarget {
    BufferRange color, keys;
    Word write_mask;
    bool additive;
};

struct IndexedMeshTargets {
    Word width{}, height{}, depth{};
    std::vector<IndexedMeshTarget> targets; // Dense MRT slots in export order.
    bool packed{}; // Single RGB10A2_UNORM volume, otherwise RGBA16_FLOAT.
    Word pixel_bytes() const { return packed ? 4 : 8; }
};

// Geometry alone can identify compatible consecutive passes. It does not
// establish snapshot ownership or authorize writeback.
inline IndexedMeshTargets indexed_mesh_layout(const IndexedDrawStep& draw) try {
    (void)indexed_mesh_plan(draw);
    const auto at = draw.indices.draw_offset;
    auto get = [&](Word reg) { return register_value(draw.registers,0xa000 + reg); };
    auto require = [&](Word reg) {
        auto value = get(reg);
        if (!value) throw Error{"missing_indexed_register",at,0xa000 + reg,4};
        return *value;
    };
    // State.cpp ColorWriteMask and SPI_SHADER_COL_FORMAT. Admit only
    // full FP16_ABGR exports to a packed volume or one/two RGBA16F volumes.
    const Word mask = require(0x8e);
    if ((mask != 0xf && mask != 0xff) || require(0x8f) != mask ||
        require(0x1c5) != (mask == 0xf ? 0x4u : 0x44u))
        throw Error{"unsupported_mesh_color_mask",at};
    if (get(0x202).value_or(0xcc0010) != 0xcc0010)
        throw Error{"unsupported_color_control",at};
    if (require(0x200) || require(0x203) != 0x10 || get(0).value_or(0))
        throw Error{"unsupported_depth_stencil",at};
    if (require(0x2f8) || get(0x30e).value_or(UINT32_MAX) != UINT32_MAX ||
        get(0x30f).value_or(UINT32_MAX) != UINT32_MAX)
        throw Error{"unsupported_multisampling",at};

    IndexedMeshTargets result;
    result.packed = get(0x31c) == 0x10008024u;
    if (result.packed && mask != 15) throw Error{"unsupported_mesh_color_mask",at};
    for (Word slot = 0; slot < (mask == 0xf ? 1u : 2u); ++slot) {
        const auto ranges = result.packed ? indexed_packed_volume_target(get,slot).ranges :
                                           rgba16_dcc_volume_ranges(get,slot);
        if (require(0x323 + 15*slot) || require(0x324 + 15*slot))
            throw Error{result.packed ? "unsupported_packed_dcc_target" : "unsupported_rgba16_dcc_target",at};
        const auto dims = require(0x3b0 + slot);
        const Word width = 1 + (dims >> 14), height = 1 + (dims & 16383);
        const Word depth = 1 + (require(0x3b8 + slot) & 0x1fff);
        if (!slot) {
            result.width = width;
            result.height = height;
            result.depth = depth;
        } else if (width != result.width || height != result.height || depth != result.depth) {
            throw Error{"mesh_target_dimensions",at};
        }
        const auto blend = decode_blend_equations(require(0x1e0 + slot),at);
        constexpr BlendEquation sum{BlendFactor::one,BlendFactor::one,BlendOperation::add};
        if (blend.enabled && (result.packed || blend.color != sum || blend.alpha != sum))
            throw Error{"unsupported_blend",at};
        const IndexedMeshTarget target{{ranges.address,ranges.bytes},{ranges.key_address,ranges.key_bytes},
                                       (mask >> (slot*4)) & 15u,blend.enabled};
        if (!draw.indices.automatic) {
            const Address start = draw.indices.address;
            const auto bytes = indexed_mesh_index_descriptor(draw.indices)[2];
            for (auto plane : {target.color,target.keys})
                if (plane.address < start + bytes && start < plane.address + plane.bytes)
                    throw Error{"indexed_index_alias",at,plane.address,plane.bytes};
        }
        for (const auto& previous : result.targets)
            for (auto a : {previous.color,previous.keys})
                for (auto b : {target.color,target.keys})
                    if (a.address < b.address+b.bytes && b.address < a.address+a.bytes)
                        throw Error{"mesh_target_alias",at,b.address,b.bytes};
        result.targets.push_back(target);
    }
    if (result.width > 2048 || result.height > 2048 || result.depth > 2048)
        throw Error{"unsupported_rgba16_volume",at};
    return result;
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

// AnyPS5 7251c7a8 State.cpp DecodeState and DrawDecode.cpp decodeDraw.
// Packed ancillary carries the rasterized layer only when the color view
// is layered and PA_CL_VS_OUT_CNTL enables the render target index export.
inline bool indexed_mesh_pixel_layer(const IndexedDrawStep& draw, bool ancillary) {
    if (!ancillary) return false;
    const auto control = register_value(draw.registers,0xa207);
    if (!control) throw Error{"missing_indexed_register",draw.indices.draw_offset,0xa207,4};
    return indexed_mesh_layout(draw).depth > 1 && (*control & (1u << 18)) != 0;
}

inline IndexedMeshTargets indexed_mesh_targets(const IndexedDrawStep& draw,
                                               std::span<const Snapshot> memory) try {
    auto result = indexed_mesh_layout(draw);
    size_t remaining = indexed_range_payload_limit;
    for (const auto& target : result.targets)
        for (auto plane : {target.color,target.keys}) {
            if (plane.bytes > remaining) throw Error{"indexed_working_set_limit",0};
            remaining -= plane.bytes;
            resource_range(plane.address,plane.bytes,memory);
            const auto it = std::ranges::find(memory,plane.address,&Snapshot::address);
            if (it == memory.end() || it->data.size() != plane.bytes)
                throw Error{"invalid_mesh_snapshot",draw.indices.draw_offset,plane.address,plane.bytes};
        }
    return result;
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}

inline DccCaptureRanges indexed_mesh_planes(const IndexedMeshTargets& layout, size_t slot) {
    if (slot >= layout.targets.size() || layout.targets.size() > 2)
        throw Error{"invalid_indexed_target_slot",0};
    const auto& target = layout.targets[slot];
    if (layout.width > 2048 || layout.height > 2048 || !layout.depth || layout.depth > 2048 ||
        target.color.bytes > indexed_range_payload_limit || target.write_mask != 15)
        throw Error{"unsupported_rgba16_volume",0};
    if (layout.packed) {
        const auto v = indexed_packed_volume_planes(target.color.address,target.keys.address,
                                                     layout.width,layout.height,layout.depth);
        if (layout.targets.size() != 1 || target.additive || v.ranges.bytes != target.color.bytes ||
            v.ranges.key_bytes != target.keys.bytes)
            throw Error{"invalid_dcc_range",0};
        return v.ranges;
    }
    const auto ranges = rgba16_dcc_planes(target.color.address,target.keys.address,
                                         layout.width,layout.height,layout.depth);
    if (ranges.bytes != target.color.bytes || ranges.key_bytes != target.keys.bytes)
        throw Error{"invalid_dcc_range",0};
    return ranges;
}

inline std::vector<uint8_t> indexed_mesh_linear(const IndexedMeshTargets& layout, size_t slot,
                                                std::span<const Snapshot> memory) {
    const auto ranges = indexed_mesh_planes(layout,slot);
    const auto slice = color_tiles(ranges.address,layout.width,layout.height,
        layout.packed ? TiledPixelFormat::rgb10a2_unorm : TiledPixelFormat::rgba16_float);
    if (layout.packed) return indexed_packed_volume_linear({slice,layout.depth,ranges},memory);
    return indexed_volume_linear(slice,layout.depth,ranges,memory);
}

// Expand the old allocation before retiring DCC. Padding can share a
// compressed block with active pixels and must keep its materialized value.
inline std::vector<Resource> indexed_mesh_writeback(const IndexedMeshTargets& layout, size_t slot,
        std::span<const Snapshot> memory, std::span<const uint8_t> linear) {
    const auto ranges = indexed_mesh_planes(layout,slot);
    const auto stride = layout.pixel_bytes();
    if (linear.size() != size_t(layout.width)*layout.height*layout.depth*stride)
        throw Error{"invalid_guest_surface_write_extent",0,ranges.address,linear.size()};
    const auto slice = color_tiles(ranges.address,layout.width,layout.height,
        layout.packed ? TiledPixelFormat::rgb10a2_unorm : TiledPixelFormat::rgba16_float);
    std::vector<uint8_t> native;
    if (layout.packed) native = indexed_packed_volume_native({slice,layout.depth,ranges},memory);
    else {
        const auto color = resource_range(ranges.address,ranges.bytes,memory);
        const auto keys = resource_range(ranges.key_address,ranges.key_bytes,memory);
        const auto key = keys.front();
        if (!std::ranges::all_of(keys,[key](auto k) { return k == key; }))
            throw Error{"mixed_dcc_keys",0,ranges.key_address,ranges.key_bytes};
        if (key != 0xff && key != 0x10 && (key & 0x3f))
            throw Error{"unsupported_dcc_key",0,ranges.key_address,ranges.key_bytes};
        native.resize(ranges.bytes);
        if (key == 0xff) std::memcpy(native.data(),color.data(),color.size());
        else if (key) {
            std::array<uint8_t,8> clear{};
            if (key & 0x80) clear[1] = clear[3] = clear[5] = 0x3c;
            if (key & 0x40) clear[7] = 0x3c;
            for (size_t i = 0; i < native.size(); i += 8)
                std::memcpy(native.data()+i,key == 0x10 ? color.data()+(i & ~size_t{255}) : clear.data(),8);
        }
    }
    auto src = linear.data();
    for (Word z=0; z<layout.depth; ++z)
        for (Word y=0; y<layout.height; ++y)
            for (Word x=0; x<layout.width; ++x) {
                std::memcpy(native.data()+indexed_volume_offset(slice,x,y,z),src,stride);
                src += stride;
            }
    std::vector<Resource> writes;
    writes.push_back({ranges.address,std::move(native)});
    writes.push_back({ranges.key_address,std::vector<uint8_t>(ranges.key_bytes,0xff)});
    return writes;
}
}
