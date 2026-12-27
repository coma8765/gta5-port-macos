#pragma once

#include "gpu/buffer_view.hpp"
#include <array>

namespace ps5::gpu {
namespace indexed_r16_detail {
// AnyPS5 7251c7a8 TextureTiling.cpp GetBlockLayout/GetMipTailLayout,
// FillTiledMipLayout. Two-byte SW_64KB_S tiles are 256 x 128. Levels
// fitting 128 x 128 share block zero, with origins from kMipTailThin64KB[1].
// Larger levels follow the tail in reverse order, each independently padded.
struct Position { Word block, x, y; };
inline constexpr std::array<Position,11> positions{{
    {43,0,0}, {11,0,0}, {3,0,0}, {1,0,0},
    {0,128,0}, {0,0,64}, {0,64,0}, {0,0,32}, {0,32,0}, {0,16,16}, {0,0,24}
}};
// Both supported chains end at 2x2. Reverse packing puts the 1024
// chain at exactly the same offsets as levels 1..10 of the 2048 chain.
// The complete backing uniquely determines the table's first entry.
inline constexpr size_t backing = (1+2+8+32+128)*65536;
inline constexpr size_t smaller = size_t(positions[0].block)*65536;
inline constexpr size_t first_level(size_t bytes) {
    return bytes==backing ? 0 : bytes==smaller ? 1 : positions.size();
}

inline constexpr size_t descriptor_bytes(std::span<const Word> d) {
    if (d.size()!=8 || (d[1]&~255u)!=0xc0d00000 || d[4] || d[6] || d[7]) return 0;
    if (d[2]==0x1ffc1ff && d[5]==0x7000a0) return backing;
    if (d[2]==0xffc0ff && d[5]==0x700090) return smaller;
    return 0;
}
}

struct IndexedR16Mip {
    Address address;
    size_t bytes; // Complete backing, including all unselected siblings.
    Word width, height, level;

    size_t offset(Word x, Word y) const {
        const auto first = indexed_r16_detail::first_level(bytes);
        if (level >= indexed_r16_detail::positions.size()-first || width != (2048u >> (first+level)) ||
            height != width || x >= width || y >= height)
            throw Error{"invalid_indexed_r16_mip_coordinates",0,address,bytes,"resource"};
        const auto location = indexed_r16_detail::positions[first+level];
        const auto block = location.block + (y/128)*((width+255)/256) + x/256;
        x = x%256 + location.x;
        y = y%128 + location.y;
        // TextureDetile.comp standardOffset and standard64Extra. Each
        // 8 x 8 cell starts at byte bits X3,Y3,X4,Y4,...,X7.
        Word within = (x&7)*2 + (y&7)*16;
        for (Word i=0; i<5; ++i) within |= ((x>>(3+i))&1) << (7+2*i);
        for (Word i=0; i<4; ++i) within |= ((y>>(3+i))&1) << (8+2*i);
        return block*65536 + within;
    }
};

inline bool indexed_r16_mip_control(Word control) {
    const Word level = (control>>12)&15;
    return level < indexed_r16_detail::positions.size() && control == (0x90900204u | (level*0x11000));
}

inline IndexedR16Mip indexed_r16_mip(Address base, Word level, size_t bytes = indexed_r16_detail::backing) {
    const auto first = indexed_r16_detail::first_level(bytes);
    if (!base || base%65536 || level >= indexed_r16_detail::positions.size()-first)
        throw Error{"invalid_indexed_r16_mip",0,base,0,"resource"};
    check_resource_range(base,bytes);
    const Word side = 2048u >> (first+level);
    return {base,bytes,side,side,level};
}

// MAX_MIP determines the complete allocation independently of the
// single BASE_LEVEL == LAST_LEVEL exposed to compute.
inline IndexedR16Mip indexed_r16_mip(std::span<const Word> d) {
    const auto bytes = indexed_r16_detail::descriptor_bytes(d);
    if (!bytes || !indexed_r16_mip_control(d[3]) || ((d[3]>>12)&15) > ((d[5]>>4)&15))
        throw Error{"unsupported_indexed_r16_mip",0};
    const auto base = (Address(d[0])<<8) | (Address(d[1]&255)<<40);
    return indexed_r16_mip(base,(d[3]>>12)&15,bytes);
}

inline constexpr bool indexed_r16_chain_control(Word control) {
    return control == 0x90990204 || control == 0x909a0204;
}

// Pixel sampling exposes every level from zero through MAX_MIP.
inline IndexedR16Mip indexed_r16_chain(std::span<const Word> d) {
    const auto bytes = indexed_r16_detail::descriptor_bytes(d);
    if (!bytes || !indexed_r16_chain_control(d[3]) || ((d[3]>>16)&15)!=((d[5]>>4)&15))
        throw Error{"unsupported_indexed_r16_chain",0};
    return indexed_r16_mip((Address(d[0])<<8) | (Address(d[1]&255)<<40),0,bytes);
}
}
