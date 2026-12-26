#pragma once

#include "gpu/buffer_view.hpp"

#include <cstring>

namespace ps5::gpu {
inline Word standard_bc16_offset(Word x, Word y) {
    // TextureDetile.comp standardOffset + standard64Extra at
    // 16 bytes per element. The first 4x4 blocks are column-major.
    Word offset = ((y & 3) << 4) | ((x & 3) << 6);
    for (Word i = 2; i < 6; ++i) {
        const Word pair = ((y >> i) & 1) | (((x >> i) & 1) << 1);
        offset |= pair << (4 + 2*i);
    }
    return offset;
}

struct IndexedBC7 {
    Word width, height, layers;
    bool srgb;
    std::vector<uint8_t> linear; // Tight rows of compressed 4x4 blocks, slice by slice.
};

// AnyPS5 7251c7a8 GuestTextureResource.cpp and TextureFormat.cpp.
// Single-mip standard 64 KiB 2D array, base layer zero, BC7 UNORM.
inline IndexedBC7 indexed_bc7(std::span<const Word> d, std::span<const Snapshot> memory) {
    if (d.size() != 8 || (d[1] & ~0xc00000ffu) != (181u << 20) || (d[2] & ~0x0fffcfffu) ||
        d[3] != 0xd0900fac || d[4] > 0x1fff || d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_indexed_bc7", 0};
    const Address base = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
    if (!base || base % 65536) throw Error{"invalid_indexed_bc7_base", 0, base, 0, "resource"};
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    const Word layers = d[4] + 1;

    // TextureTiling.cpp FillTiledMipLayout pads each slice independently.
    const Word columns = (width + 3) / 4, rows = (height + 3) / 4;
    const Word pitch = (columns + 63) / 64;
    const Word tile_rows = (rows + 63) / 64;
    const Address bytes = Address(layers) * tile_rows * pitch * 65536;
    if (bytes > (128u << 20)) throw Error{"indexed_bc7_budget", 0, base, 0, "resource"};
    const auto tiled = resource_range(base,bytes,memory);
    IndexedBC7 image{width,height,layers,false,{}};
    image.linear.resize(size_t(layers) * rows * columns * 16);
    size_t dst = 0;
    for (Word layer = 0; layer < layers; ++layer)
        for (Word y = 0; y < rows; ++y)
            for (Word x = 0; x < columns; ++x) {
                const auto tile = (size_t(layer) * tile_rows + y / 64) * pitch + x / 64;
                const auto offset = standard_bc16_offset(x,y);
                std::memcpy(image.linear.data()+dst,tiled.data()+tile*65536+offset,16);
                dst += 16;
            }
    return image;
}
}
