#pragma once

#include "gpu/dcc.hpp"
#include "gpu/indexed_mesh.hpp"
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
};

// Plan complete layered attachments only. Neither DCC materialization nor
// write authority follows from an address and a matching snapshot.
inline IndexedMeshTargets indexed_mesh_targets(const IndexedDrawStep& draw,
                                               std::span<const Snapshot> memory) try {
    (void)indexed_mesh_plan(draw);
    const auto at = draw.indices.draw_offset;
    auto get = [&](Word reg) { return register_value(draw.registers,0xa000 + reg); };
    auto require = [&](Word reg) {
        auto value = get(reg);
        if (!value) throw Error{"missing_indexed_register",at,0xa000 + reg,4};
        return *value;
    };
    // State.cpp ColorWriteMask and SPI_SHADER_COL_FORMAT. Admit only
    // full FP16_ABGR exports to one or two consecutive RGBA16F volumes.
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
    for (Word slot = 0; slot < (mask == 0xf ? 1u : 2u); ++slot) {
        const auto ranges = rgba16_dcc_volume_ranges(get,slot);
        if (require(0x323 + 15*slot) || require(0x324 + 15*slot))
            throw Error{"unsupported_rgba16_dcc_target",at};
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
        if (blend.enabled && (blend.color != sum || blend.alpha != sum))
            throw Error{"unsupported_blend",at};
        const IndexedMeshTarget target{{ranges.address,ranges.bytes},{ranges.key_address,ranges.key_bytes},
                                       (mask >> (slot*4)) & 15u,blend.enabled};
        for (const auto& previous : result.targets)
            for (auto a : {previous.color,previous.keys})
                for (auto b : {target.color,target.keys})
                    if (a.address < b.address+b.bytes && b.address < a.address+a.bytes)
                        throw Error{"mesh_target_alias",at,b.address,b.bytes};
        result.targets.push_back(target);
    }
    for (const auto& target : result.targets)
        for (auto plane : {target.color,target.keys}) {
            resource_range(plane.address,plane.bytes,memory);
            const auto it = std::ranges::find(memory,plane.address,&Snapshot::address);
            if (it == memory.end() || it->data.size() != plane.bytes)
                throw Error{"invalid_mesh_snapshot",at,plane.address,plane.bytes};
        }
    return result;
} catch (Error& e) {
    e.offset = draw.indices.draw_offset;
    throw;
}
}
