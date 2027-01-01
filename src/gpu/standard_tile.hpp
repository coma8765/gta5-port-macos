#pragma once

#include <cstdint>

namespace ps5::gpu {
// AnyPS5 7251c7a8 TextureDetile.comp, standardOffset and standard64Extra.
// Coordinates are elements within one thin Standard64KB tile. For BC7
// each element is a complete 4x4 block, addressed like RGBA32_UINT.
template<unsigned Bytes>
constexpr uint32_t standard_tile_offset(uint32_t x, uint32_t y) {
    static_assert(Bytes == 2 || Bytes == 16);
    auto spread = [](uint32_t bits) {
        bits = (bits | (bits << 4)) & 0x10fu;
        bits = (bits | (bits << 2)) & 0x133u;
        return (bits | (bits << 1)) & 0x155u;
    };
    if constexpr (Bytes == 16)
        return ((y & 3) << 4) | ((x & 3) << 6) | (spread(y >> 2) << 8) | (spread(x >> 2) << 9);
    else
        return ((x & 7) << 1) | ((y & 7) << 4) | (spread(x >> 3) << 7) | (spread(y >> 3) << 8);
}
}
