#pragma once

#include "gpu/submission.hpp"
#include "gpu/tiled.hpp"

#include <algorithm>
#include <cstring>

namespace ps5::gpu {
struct DccSampleLayout {
    BufferRange color, keys;
    Word width, height;
};

// Shared storage geometry for validated single-level R64KBX T# and
// CB_COLOR descriptors. Only the four-byte tile extent is shared with RGBA8.
inline DccSampleLayout rgb10a2_dcc_layout(Address color, Address keys, Word width, Word height) {
    const auto tile = rgba_tiles(color,width,height);
    const size_t pages = size_t((tile.width + 511)/512) * ((tile.height + 511)/512);
    const auto n = std::max(tile.size / 256, pages * 4096);
    check_resource_range(keys,n);
    if (!keys || keys % 4096 || (keys < tile.address + tile.size && tile.address < keys + n))
        throw Error{"invalid_dcc_range",0,keys,n,"resource"};
    return {{tile.address,tile.size},{keys,n},tile.width,tile.height};
}

// AnyPS5 7251c7a8 GuestTextureResource.cpp and DccMetadata.cpp.
// Single-slice, single-level R64KBX RGB10A2_UNORM with identity selectors.
inline DccSampleLayout dcc_sampled_layout(std::span<const Word,8> image) {
    if ((image[1] & ~0xc00000ffu) != (50u << 20) || (image[2] & ~0x0fffcfffu) ||
        image[3] != 0x91b00fac || image[4] || image[5] != 0x700000 ||
        (image[6] & 0xffffff) != 0x6b0000)
        throw Error{"unsupported_packed_dcc_image",0};
    const Address color = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
    const Address keys = (Address(image[7]) << 16) | (Address(image[6] >> 24) << 8);
    return rgb10a2_dcc_layout(color, keys, 1 + (image[1] >> 30) + ((image[2] & 4095) << 2),
                             1 + (image[2] >> 14));
}

// Both planes are complete, including their independent padding. Validate
// every key before modifying the private copy. Mixed metadata needs its
// own address equation and must never be treated as raw color.
inline void materialize_dcc_sample(const DccSampleLayout& layout, std::span<uint8_t> color,
                                   std::span<const uint8_t> keys) {
    if (color.empty() || color.size() != layout.color.bytes || color.size() % 256 ||
        keys.size() != layout.keys.bytes || color.size()/256 > keys.size())
        throw Error{"invalid_dcc_snapshot",0};
    const auto key = keys.front();
    if (!std::ranges::all_of(keys,[key](auto k) { return k == key; }))
        throw Error{"mixed_dcc_keys",0,layout.keys.address,keys.size(),"resource"};
    if (key == 0xff) return;
    if (key != 0x10 && (key & 0x3f))
        throw Error{"unsupported_dcc_key",0,layout.keys.address,keys.size(),"resource"};
    // Constant clear encodes RGB and alpha independently. ClearSingle
    // instead stores the first packed texel of each physical 256-byte block.
    const Word clear = (key & 0x80 ? 0x3fffffffu : 0u) | (key & 0x40 ? 0xc0000000u : 0u);
    for (size_t i = 0; i < color.size(); i += 256) {
        auto* dst = color.data() + i;
        if (key != 0x10) std::memcpy(dst,&clear,4);
        for (size_t n = 4; n < 256; n *= 2) std::memcpy(dst+n,dst,n);
    }
}
}
