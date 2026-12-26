#pragma once

#include "gpu/indexed_bc7.hpp"
#include "gpu/indexed_sampled.hpp"

namespace ps5::gpu {
// Single-layer, square, full Standard64KB chains. BC5 and BC7 stay
// compressed; host texture formats supply channel and sRGB interpretation.
enum class IndexedMipFormat { bgra8_unorm, bc5_unorm, bc7_srgb };

struct IndexedMipLayout {
    Address address;
    size_t bytes;
    Word width, height, levels;
    IndexedMipFormat format;
};

inline bool indexed_mip_control(Word control) {
    return control == 0x90980f2e || control == 0x9098022c || control == 0x909b0fac;
}

namespace indexed_mip_detail {
// AnyPS5 7251c7a8 TextureTiling.cpp GetMipTailLayout, FillTiledMipLayout.
// The tail occupies block zero. Larger levels follow smallest first.
// For these full square chains the tail starts at half a block in X.
inline size_t first_block(Word side, Word block_side) {
    if (side < block_side) return 0;
    size_t start = 1; // tail
    for (Word n = side/2; n >= block_side; n /= 2)
        start += size_t(n/block_side)*(n/block_side);
    return start;
}
}

inline IndexedMipLayout indexed_mip_layout(std::span<const Word> d) {
    if (d.size() != 8 || !indexed_mip_control(d[3]) || (d[2] & ~0x0fffcfffu) ||
        d[4] || d[6] || d[7])
        throw Error{"unsupported_indexed_mip",0};
    const Word last = (d[3] >> 16) & 15;
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    const Word format = d[3] == 0x90980f2e ? 56 : d[3] == 0x9098022c ? 177 : 182;
    if ((d[1] & ~0xc00000ffu) != (format << 20) || width != height || width != (1u << last) ||
        d[5] != (0x700000u | (last << 4)))
        throw Error{"unsupported_indexed_mip",0};
    const Address base = (Address(d[0]) << 8) | (Address(d[1]&255) << 40);
    if (!base || base % 65536)
        throw Error{"invalid_indexed_mip_base",0,base,0,"resource"};
    const Word side = format == 56 ? width : width/4;
    const Word block = format == 56 ? 128 : 64;
    const size_t bytes = 65536 * (indexed_mip_detail::first_block(side,block) + (side/block)*(side/block));
    check_resource_range(base,bytes);
    return {base,bytes,width,height,last+1,format == 56 ? IndexedMipFormat::bgra8_unorm :
           format == 177 ? IndexedMipFormat::bc5_unorm : IndexedMipFormat::bc7_srgb};
}

inline std::vector<uint8_t> indexed_mip_level(const IndexedMipLayout& layout,
                                              std::span<const uint8_t> raw, Word level) {
    const bool bgra = layout.format == IndexedMipFormat::bgra8_unorm;
    const bool bc7 = layout.format == IndexedMipFormat::bc7_srgb;
    const Word last = bc7 ? 11 : 8;
    const Word block = bgra ? 128 : 64, stride = bgra ? 4 : 16;
    const Word full = (1u<<last) / (bgra ? 1 : 4);
    const auto blocks = indexed_mip_detail::first_block(full,block) + (full/block)*(full/block);
    if ((!bgra && !bc7 && layout.format != IndexedMipFormat::bc5_unorm) ||
        layout.width != (1u<<last) || layout.height != layout.width ||
        layout.levels != last+1 || level > last || raw.size() != layout.bytes || raw.size() != blocks*65536)
        throw Error{"invalid_indexed_mip_level",level};
    const Word side = std::max(1u,full>>level);
    const auto start = indexed_mip_detail::first_block(side,block);
    // kMipTailThin64KB for four- and sixteen-byte elements. Even
    // sub-4x4 BC levels occupy one complete block at distinct positions.
    Word x0 = 0, y0 = 0;
    if (!start) {
        constexpr Word positions[][2] = {{64,0},{0,64},{32,0},{0,32},{16,0},{8,16},{0,24},{0,16}};
        const Word first = bgra ? last-6 : last-7;
        x0 = positions[level-first][0] / (bgra ? 1 : 2);
        y0 = positions[level-first][1] / (bgra ? 1 : 2);
    }
    std::vector<uint8_t> linear(size_t(side)*side*stride);
    for (Word y=0; y<side; ++y) for (Word x=0; x<side; ++x) {
        const auto tile = start + (y/block)*(side/block) + x/block;
        const Word tx = x0 + x%block, ty = y0 + y%block;
        const auto offset = tile*65536 + (bgra ? standard_texel_offset<128>(128,tx,ty) :
                                                standard_bc16_offset(tx,ty));
        if (offset+stride > raw.size()) throw Error{"invalid_indexed_mip_level",level};
        std::memcpy(linear.data()+(size_t(y)*side+x)*stride,raw.data()+offset,stride);
    }
    return linear;
}
}
