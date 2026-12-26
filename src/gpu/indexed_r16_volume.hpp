#pragma once

#include "gpu/buffer_view.hpp"

namespace ps5::gpu {

// AnyPS5 7251c7a8 TextureTiling.cpp, GetBlockLayout and FillTiledMipLayout.
// SW_64KB_R_X uses thin 256x128 blocks for two-byte elements. Every Z
// slice has its own padded XY grid, unlike SW_64KB_S thick volumes.
struct IndexedR16Volume {
    Address address;
    std::size_t bytes;
    Word width, height, depth;

    std::size_t offset(Word x, Word y, Word z) const {
        if (x >= width || y >= height || z >= depth)
            throw Error{"indexed_r16_volume_coordinates",0,address,bytes,"resource"};
        const auto row = std::size_t(z) * ((height + 127) / 128) + y / 128;
        const auto block = row * ((width + 255) / 256) + x / 256;
        // TextureSwizzleEquations.hpp (27,2), TextureDetile.comp equationBit.
        // Bits 8..11 mix XY with the low four bits of the absolute slice.
        const Word pipes = (((x ^ y ^ z) & 8) << 5) |
                           (((x ^ y ^ (z << 2)) & 16) << 5) |
                           (((x ^ (y << 1) ^ (z << 5)) & 64) << 4) |
                           ((((x << 1) ^ y ^ (z << 6)) & 64) << 5);
        const Word within = ((x & 7) << 1) | ((y & 7) << 4) | ((x & 8) << 4) |
                            pipes | ((y & 16) << 8) | ((x & 64) << 7) |
                            ((y & 64) << 8) | ((x & 128) << 8);
        return block * 65536 + within;
    }
};

inline IndexedR16Volume indexed_r16_volume(Address address, Word width, Word height, Word depth) {
    if (!width || width > 16384 || !height || height > 16384 || !depth || depth > 8192)
        throw Error{"unsupported_indexed_r16_volume",0};
    if (!address || address % 65536)
        throw Error{"invalid_indexed_r16_volume_base",0,address,0,"resource"};
    const Address bytes = Address((width + 255) / 256) * ((height + 127) / 128) * depth * 65536;
    check_resource_range(address,bytes);
    return {address,std::size_t(bytes),width,height,depth};
}

// The registered R16_FLOAT descriptor selects (R,0,0,1). Only the reflected
// storage view has identity selectors. All other fields must stay identical.
inline IndexedR16Volume indexed_r16_volume(std::span<const Word> d, bool storage = false) {
    if (d.size() != 8 || (d[1] & ~0xc00000ffu) != (13u << 20) || (d[2] & ~0x0fffcfffu) ||
        d[3] != (storage ? 0xa1b00facu : 0xa1b00204u) || d[4] > 0x1fff ||
        d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_indexed_r16_volume",0};
    const Address address = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    const Word depth = 1 + d[4];
    return indexed_r16_volume(address,width,height,depth);
}

}
