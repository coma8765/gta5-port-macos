#pragma once

#include "gpu/indexed_limits.hpp"
#include "gpu/indexed_sampled.hpp"

#include <algorithm>

namespace ps5::gpu {
inline bool indexed_unorm_array_control(Word control) {
    return control == 0xd0500204 || control == 0xd0900204 ||
           control == 0xd050022c || control == 0xd090022c ||
           control == 0xd0500f2e || control == 0xd0900f2e;
}

struct IndexedUnormArrayLayout {
    Address address;
    Word width, height, layers;
    bool rg;
    Word block_width, texel_bytes;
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
    const Word format = d[1] & ~0xc00000ffu;
    const bool bgra = (d[3] & 0xfff) == 0xf2e;
    const bool r8 = !rg && !bgra && format == (1u << 20);
    if (!r8 && format != ((bgra ? 56u : rg ? 14u : 7u) << 20))
        throw Error{"unsupported_indexed_unorm_array",0};
    const Address base = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    const Word layers = d[4] + 1;
    const bool large = ((d[3] >> 20) & 31) == 9;
    const Word block_bytes = large ? 65536 : 4096;
    const Word bw = bgra ? (large ? 128 : 32) : (large ? 256 : 64);
    const Word texel_bytes = bgra ? 4 : r8 ? 1 : 2;
    const Word bh = block_bytes / (bw * texel_bytes);
    if (!base || base % block_bytes)
        throw Error{"invalid_indexed_unorm_array_base",0,base,0,"resource"};
    const size_t slice = size_t((width+bw-1)/bw)*((height+bh-1)/bh)*block_bytes;
    const size_t bytes = slice*layers;
    if (bytes > indexed_range_payload_limit)
        throw Error{"indexed_unorm_array_budget",0,base,bytes,"resource"};
    check_resource_range(base,bytes);
    return {base,width,height,layers,rg,bw,texel_bytes,slice,bytes};
}

struct IndexedUnormArray {
    Word width, height, layers;
    bool rg;
    Word texel_bytes;
    std::vector<uint8_t> linear;
};

inline IndexedUnormArray indexed_unorm_array(std::span<const Word> d, std::span<const Snapshot> memory) {
    const auto a = indexed_unorm_array_layout(d);
    const auto tiled = resource_range(a.address,a.bytes,memory);
    IndexedUnormArray image{a.width,a.height,a.layers,a.rg,a.texel_bytes,{}};
    image.linear.resize(size_t(a.layers)*a.width*a.height*a.texel_bytes);
    size_t out = 0;
    if (a.texel_bytes == 4) {
        // Format 56 with Z,Y,X,W selectors. Keep the bytes in guest order
        // for a BGRA8Unorm view. Each layer starts at a padded tile boundary.
        for (Word layer=0; layer<a.layers; ++layer)
            for (Word y=0; y<a.height; ++y)
                for (Word x=0; x<a.width; ++x) {
                    const auto offset = a.block_width == 32 ? standard_texel_offset<32>(a.width,x,y) :
                                                              standard_texel_offset<128>(a.width,x,y);
                    std::copy_n(tiled.data()+layer*a.slice_bytes+offset,4,image.linear.data()+out);
                    out += 4;
                }
        return image;
    }
    const Word bw = a.block_width, bh = bw/a.texel_bytes, columns = (a.width+bw-1)/bw;
    const Word block = bw*bw;
    // AnyPS5 TextureDetile.comp::standardOffset and standard64Extra.
    // R8 uses a 16x32 cell followed by X4,Y5,X5,Y6,X6,Y7,X7.
    // Two-byte formats interleave from X3,Y3 after an 8x8 cell.
    for (Word layer=0; layer<a.layers; ++layer) {
        for (Word y=0; y<a.height; ++y) {
            const auto row = layer*a.slice_bytes + size_t(y/bh)*columns*block;
            for (Word x=0; x<a.width; ++x) {
                Word offset;
                if (a.texel_bytes == 1) {
                    offset = (x&15) | ((y&31)<<4) | ((x&16)<<5) | ((y&32)<<5) |
                             ((x&32)<<6) | ((y&64)<<6) | ((x&64)<<7) | ((y&128)<<7) | ((x&128)<<8);
                } else {
                    offset = (x&7)*2 + (y&7)*16;
                    for (unsigned i=0; i<5; ++i) offset |= ((x >> (3+i)) & 1u) << (7+2*i);
                    for (unsigned i=0; i<4; ++i) offset |= ((y >> (3+i)) & 1u) << (8+2*i);
                }
                const auto src = row + (x/bw)*block + (offset & (block-1));
                image.linear[out++] = tiled[src];
                if (a.texel_bytes == 2) image.linear[out++] = tiled[src+1];
            }
        }
    }
    return image;
}
}
