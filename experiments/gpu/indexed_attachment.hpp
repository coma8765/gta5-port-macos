#pragma once

#include "gpu/dcc.hpp"
#include "gpu/linear_color.hpp"
#include "gpu/submission.hpp"

namespace ps5::gpu {
struct IndexedAttachment {
    BufferRange color, keys;
    Word width, height;
    bool linear_rg16;
};

// Slot zero only. Derive the output footprint without reading guest pixels.
// The caller still checks ownership and aliases with the entire submission.
inline IndexedAttachment indexed_attachment(const IndexedDrawStep& draw) try {
    const auto& indices = draw.indices;
    auto get = [&](Word reg) { return register_value(draw.registers, 0xa000 + reg); };
    const auto info = get(0x31c);
    IndexedAttachment out{};
    if (info == 0x40714 || info == 0x8828) {
        const bool rg16 = info == 0x40714;
        const auto layout = rg16 ? linear_rg16_target_from_cx(get) : linear_bgra_target_from_cx(get);
        out = {{layout.address, layout.bytes}, {}, layout.width, layout.height, rg16};
    } else {
        // DccLayout checks the color and metadata extents, including overlap.
        const auto layout = dcc_target_layout_from_cx(get);
        out = {{layout.address, layout.bytes}, {layout.key_address, layout.key_bytes},
               layout.width, layout.height, false};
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

// Only an unchanged dense RG16_FLOAT view may continue in the same pass.
// Equal byte counts alone do not establish the same row pitch or format.
inline bool same_indexed_attachment(const IndexedDrawStep& a, const IndexedDrawStep& b) {
    try {
        const auto left = indexed_attachment(a);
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
