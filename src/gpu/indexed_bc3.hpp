#pragma once

#include "gpu/submission.hpp"
#include "gpu/standard_tile.hpp"
#include <array>
#include <cstring>

namespace ps5::gpu {
// AnyPS5 7251c7a8 TextureFormat.cpp and TextureTiling.cpp. Format 174
// represents a 4x4 BC3 sRGB block in 16 bytes. For this complete 128x128
// chain, even mip 0 fits the thin 64KB mip tail (32 by 64 blocks).
inline BufferRange indexed_bc3_tail(std::span<const Word,8> t, size_t draw) {
    const auto address=(Address(t[0])<<8)|(Address(t[1]&255)<<40);
    if (!address || address%65536 || (t[1]&~255u)!=0xcae00000 ||
        t[2]!=0x001fc01f || t[3]!=0x90970fac || t[4] || t[5]!=0x700070 || t[6] || t[7])
        throw Error{"invalid_indexed_bc3_tail",draw};
    check_resource_range(address,65536);
    return {address,65536};
}

// Offsets are in whole blocks. The last three levels each use one
// complete block, including levels whose logical extent is below 4x4.
inline void indexed_bc3_levels(std::span<const uint8_t> tile, size_t draw, auto&& visit) {
    if (tile.size()!=65536) throw Error{"invalid_indexed_bc3_tile",draw};
    constexpr Word origins[][2]={{32,0},{0,32},{16,0},{0,16},{8,0},{4,8},{0,12},{0,8}};
    std::vector<uint8_t> level(32*32*16);
    for (Word i=0;i<8;++i) {
        const Word side=128u>>i;
        const Word blocks=(side+3)/4;
        const auto [x0,y0]=origins[i];
        for (Word y=0;y<blocks;++y)
            for (Word x=0;x<blocks;++x)
                std::memcpy(level.data()+16*(x+y*blocks),
                            tile.data()+standard_tile_offset<16>(x+x0,y+y0),16);
        visit(i,side,std::span<const uint8_t>(level.data(),blocks*blocks*16),blocks*16);
    }
}
}
