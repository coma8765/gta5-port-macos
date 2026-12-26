#pragma once
#include <optional>

#include "gpu/dcc.hpp"
#include "gpu/guest_surface_write.hpp"

namespace ps5::gpu {
// AnyPS5 TextureFormat.cpp and DccMetadata.cpp. BGRA selectors are handled
// by the Metal view. ClearSingle stores one texel per 256-byte block.
struct IndexedBgra {
    Word width, height;
    bool srgb;
    std::vector<uint8_t> linear;
};

inline DccCaptureRanges indexed_bgra_layout(std::span<const Word,8> d) {
    const auto format = (d[1] >> 20) & 511;
    const bool plain = !d[6] && !d[7];
    if ((format != 56 && format != 130) || (d[1] & ~0xdff000ffu) || (d[2] & ~0x0fffcfffu) ||
        d[3] != 0x91b00f2e || d[4] || d[5] != 0x700000 || (!plain && (d[6] & 0xffffff) != 0x6b0000))
        throw Error{"unsupported_indexed_bgra",0};
    const auto surface = rgba_tiles((Address(d[0]) << 8) | (Address(d[1] & 255) << 40),
        1 + (d[1] >> 30) + ((d[2] & 4095) << 2), 1 + (d[2] >> 14));
    if (plain) return {surface.address,surface.size,0,0};
    const Address keys = (Address(d[7]) << 16) | (Address(d[6] >> 24) << 8);
    const auto size = dcc_key_count(surface);
    check_resource_range(keys,size);
    if (!keys || (keys < surface.address + surface.size && surface.address < keys + size))
        throw Error{"invalid_dcc_range",0,keys,size};
    return {surface.address,surface.size,keys,size};
}

inline IndexedBgra indexed_bgra(std::span<const Word,8> d, std::span<const Snapshot> memory) {
    const auto [base,bytes,keys,size] = indexed_bgra_layout(d);
    const auto format = (d[1] >> 20) & 511;
    const auto surface = rgba_tiles(base,1 + (d[1] >> 30) + ((d[2] & 4095) << 2),1 + (d[2] >> 14));
    const auto data = resource_range(base,bytes,memory);
    std::optional<uint8_t> key;
    if (size) {
        const auto codes = resource_range(keys,size,memory);
        key = codes.front();
        if (!std::ranges::all_of(codes,[key](auto c) { return c == *key; }))
            throw Error{"mixed_dcc_keys",0,keys,size};
        if (*key != 0xff && *key != 0x10 && (*key & 0x3f))
            throw Error{"unsupported_dcc_key",0,keys,size};
    }
    IndexedBgra result{surface.width,surface.height,format == 130,{}};
    result.linear.resize(size_t(result.width)*result.height*4);
    for (Word y=0; y<result.height; ++y)
        for (Word x=0; x<result.width; ++x) {
            auto* dst = result.linear.data() + (size_t(y)*result.width+x)*4;
            if (!key || *key == 0xff || *key == 0x10) {
                auto offset = guest_surface_offset(surface,x,y);
                if (key == 0x10) offset &= ~size_t(255);
                std::memcpy(dst,data.data()+offset,4);
            } else {
                dst[0] = dst[1] = dst[2] = (*key & 0x80) ? 255 : 0;
                dst[3] = (*key & 0x40) ? 255 : 0;
            }
        }
    return result;
}
}
