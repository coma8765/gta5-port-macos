#pragma once

#include "gpu/buffer_view.hpp"
#include "gpu/indexed_limits.hpp"

namespace ps5::gpu {
inline bool indexed_unorm_array_control(Word control) {
    return control == 0xd0500204 || control == 0xd0900204 ||
           control == 0xd050022c || control == 0xd090022c;
}

struct IndexedUnormArrayLayout {
    Address address;
    Word width, height, layers;
    bool rg;
    Word block_width;
    size_t slice_bytes, bytes;
};

// AnyPS5 7251c7a8 GuestTextureResource.cpp, TextureFormat.cpp and
// TextureTiling.cpp::GetBlockLayout. Single mip, base layer zero, thin
// standard tiles. Every layer includes its own padded edge blocks.
inline IndexedUnormArrayLayout indexed_unorm_array_layout(std::span<const Word> d) {
    if (d.size() != 8 || !indexed_unorm_array_control(d[3]) ||
        (d[2] & ~0x0fffcfffu) || d[4] >= 2048 || d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_indexed_unorm_array",0};
    const bool rg = (d[3] & 0xfff) == 0x22c;
    if ((d[1] & ~0xc00000ffu) != ((rg ? 14u : 7u) << 20))
        throw Error{"unsupported_indexed_unorm_array",0};
    const Address base = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    const Word layers = d[4] + 1;
    const Word bw = ((d[3] >> 20) & 31) == 9 ? 256 : 64;
    const Word bh = bw/2, block_bytes = bw*bh*2;
    if (!base || base % block_bytes)
        throw Error{"invalid_indexed_unorm_array_base",0,base,0,"resource"};
    const size_t slice = size_t((width+bw-1)/bw)*((height+bh-1)/bh)*block_bytes;
    const size_t bytes = slice*layers;
    if (bytes > indexed_range_payload_limit)
        throw Error{"indexed_unorm_array_budget",0,base,bytes,"resource"};
    check_resource_range(base,bytes);
    return {base,width,height,layers,rg,bw,slice,bytes};
}

struct IndexedUnormArray {
    Word width, height, layers;
    bool rg;
    std::vector<uint8_t> linear;
};

inline IndexedUnormArray indexed_unorm_array(std::span<const Word> d, std::span<const Snapshot> memory) {
    const auto a = indexed_unorm_array_layout(d);
    const auto tiled = resource_range(a.address,a.bytes,memory);
    const Word bw = a.block_width, bh = bw/2, columns = (a.width+bw-1)/bw;
    IndexedUnormArray image{a.width,a.height,a.layers,a.rg,{}};
    image.linear.resize(size_t(a.layers)*a.width*a.height*2);
    size_t out = 0;
    // AnyPS5 TextureDetile.comp::standardOffset and standard64Extra.
    // Byte bits 1..6 select a texel in an 8x8 cell. Bits 7..11 (4 KiB)
    // or 7..15 (64 KiB) interleave the higher X and Y bits, X first.
    for (Word layer=0; layer<a.layers; ++layer) {
        for (Word y=0; y<a.height; ++y) {
            const auto row = layer*a.slice_bytes + size_t(y/bh)*columns*bw*bh*2;
            for (Word x=0; x<a.width; ++x) {
                Word offset = (x&7)*2 + (y&7)*16;
                for (unsigned i=0; i<5; ++i) offset |= ((x >> (3+i)) & 1u) << (7+2*i);
                for (unsigned i=0; i<4; ++i) offset |= ((y >> (3+i)) & 1u) << (8+2*i);
                const auto src = row + (x/bw)*bw*bh*2 + (offset & (bw*bh*2-1));
                image.linear[out++] = tiled[src];
                image.linear[out++] = tiled[src+1];
            }
        }
    }
    return image;
}
}
