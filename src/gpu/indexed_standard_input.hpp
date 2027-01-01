#pragma once
#include "gpu/submission.hpp"

namespace ps5::gpu {
inline constexpr size_t indexed_array_limit = 4096ull * 65536;
struct IndexedArrayUse {
    size_t draw;
    Word slot;
    std::array<Word,8> descriptor;
};


inline bool indexed_standard_array(Word metadata, Word control) {
    const auto format=metadata&~0xc00000ffu;
    return control==0xd0900fac && (format==(50u<<20) || format==(181u<<20));
}

// AnyPS5 TextureTiling.cpp GetBlockLayout, thin Standard tiles. The full
// padded footprint of a single mip is independent of sampler filtering.
// This is a read-only geometry proof. It grants no shader binding.
struct IndexedStandardInput {
    BufferRange plane;
    Word width, height, layers;
    size_t slice_bytes;
    Word tile_width;
    bool bc7;
};

inline IndexedStandardInput indexed_standard_input(std::span<const Word,8> t, size_t draw) {
    const auto base=(Address(t[0])<<8) | (Address(t[1]&255)<<40);
    const auto format=t[1]&~0xc00000ffu;
    const bool r8=t[3]==0x90500204 && format==(1u<<20) && !t[4];
    const bool bc7=format==(181u<<20);
    const bool array=indexed_standard_array(t[1],t[3]) && t[4]<2048;
    // A 64 KiB tile stores 64x64 BC7 blocks of 4x4 texels each.
    const Word block=r8 ? 64 : bc7 ? 256 : 128;
    const size_t bytes=r8 ? 4096 : 65536;
    if ((!r8 && !array) || !base || base%bytes || (t[2]&~0x0fffcfffu) ||
        t[5]!=0x700000 || t[6] || t[7])
        throw Error{"invalid_indexed_standard_input",draw,base,0,"resource"};
    const Word width=1+(t[1]>>30)+4*(t[2]&4095), height=1+(t[2]>>14);
    const auto slice=size_t((width+block-1)/block)*((height+block-1)/block)*bytes;
    const auto extent=slice*(t[4]+1);
    if (extent>(Address{1}<<48)-base)
        throw Error{"invalid_indexed_standard_input",draw,base,extent,"resource"};
    return {{base,extent},width,height,t[4]+1,slice,block,bc7};
}

// TextureDetile.comp standardOffset, 8-bit Standard4KB. Walk only active
// texels. Padding in a partial edge block is never a shader input.
inline void for_each_indexed_r8(std::span<const Word,8> view,std::span<const uint8_t> tiles,
                                size_t draw,auto&& visit) {
    const auto layout=indexed_standard_input(view,draw);
    if (view[3]!=0x90500204 || tiles.size()!=layout.plane.bytes)
        throw Error{"invalid_indexed_r8_input",draw};
    const auto pitch=(layout.width+63)/64;
    for (Word y=0;y<layout.height;++y) for (Word x=0;x<layout.width;++x) {
        const auto block=size_t(y/64)*pitch+x/64;
        const auto byte=(x&15) | ((y&31)<<4) | ((x&16)<<5) | ((y&32)<<5) | ((x&32)<<6);
        visit(x,y,tiles[block*4096+byte]);
    }
}
}
