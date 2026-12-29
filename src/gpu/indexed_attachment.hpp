#pragma once
#include "gpu/dcc_sample.hpp"

namespace ps5::gpu {
enum class IndexedAttachmentFormat { rgb10a2_dcc, bgra8_linear, bgra8_tiled, rg16_float_linear };

struct IndexedAttachment {
    IndexedAttachmentFormat format;
    BufferRange color, keys;
    Word width, height, row_bytes; // Active row size, independent of tile padding.
};

// AnyPS5 7251c7a8 State.cpp DecodeColorBuffer and ColorTargetLayout.cpp.
// Read relative context offsets. A high address extension of zero must be
// explicitly present, just like the low address and the surface geometry.
inline IndexedAttachment indexed_attachment_from_cx(auto&& get, bool retained=false) {
    auto address = [&](Word lo, Word hi) {
        const auto high = get(hi);
        if (high > 255) throw Error{"invalid_indexed_attachment_address",0};
        return (Address(high) << 40) | (Address(get(lo)) << 8);
    };
    const auto dims = get(0x3b0);
    if (dims >> 28 || get(0x31b) || get(0x31d) || address(0x31f,0x398))
        throw Error{"unsupported_indexed_attachment_view",0};
    const Word width = 1 + (dims >> 14), height = 1 + (dims & 16383);
    const auto color = address(0x318,0x390), keys = address(0x325,0x3a8);
    const auto fmask = address(0x321,0x3a0);
    const auto info = get(0x31c), control = get(0x31e), mode = get(0x3b8);
    if (info == 0x10008024 && control == 0x180028 && mode == 0x4dc6c000 &&
        (!fmask || fmask == color)) {
        const auto layout = rgb10a2_dcc_layout(color,keys,width,height);
        return {IndexedAttachmentFormat::rgb10a2_dcc,layout.color,layout.keys,width,height,width*4};
    }
    // Same BGRA8 swap and export as the linear plane, SW_64KB_R_X
    // instead of SW_LINEAR. Reject fast clear, DCC and auxiliary planes.
    if (retained && info==0x8828 && control==0x48 && mode==0x4dc6c000 &&
        !keys && (!fmask || fmask==color)) {
        const auto tiles=rgba_tiles(color,width,height);
        return {IndexedAttachmentFormat::bgra8_tiled,{color,tiles.size},{},width,height,width*4};
    }
    const bool rg16 = info == 0x40714;
    if ((info == 0x8828 || rg16) && control == 0x48 && mode == 0x4dc00000 && !keys && !fmask) {
        // SW_LINEAR dense rows must already satisfy the 256-byte pitch.
        const size_t bytes = size_t(width)*4*height;
        if (!color || width*4 % 256)
            throw Error{rg16 ? "invalid_linear_rg16_extent" : "invalid_linear_bgra_extent",0,color,bytes,"resource"};
        check_resource_range(color,bytes);
        return {rg16 ? IndexedAttachmentFormat::rg16_float_linear : IndexedAttachmentFormat::bgra8_linear,
                {color,bytes},{},width,height,width*4};
    }
    throw Error{"unsupported_indexed_attachment_layout",0};
}
}
