#pragma once

#include "gpu/buffer_view.hpp"

namespace ps5::gpu {
// One 2D array slice, SW_64KB_Z_X, R8_UINT or R32_FLOAT. The allocation
// includes full edge blocks, while offsets are restricted to active texels.
struct ScopedStorageArray {
    Address address;
    std::size_t bytes;
    Word width, height, layers, texel_bytes;

    std::size_t offset(Word x, Word y, Word layer) const {
        if (x >= width || y >= height || layer >= layers)
            throw Error{"scoped_storage_coordinates", 0, address, bytes, "resource"};
        const Word side = texel_bytes == 1 ? 256 : 128;
        const auto pitch = (width + side - 1) / side;
        const auto block = std::size_t(y / side) * pitch + x / side;

        // AnyPS5 7251c7a8 TextureSwizzleEquations.hpp (24,1) and (24,4),
        // TextureDetile.comp equationOffset. Slice zero, no base XOR.
        // The low six texel bits interleave x0 y0 x1 y1 x2 y2.
        auto spread = [](Word v) { return (v & 1) | ((v & 2) << 1) | ((v & 4) << 2); };
        const Word low = spread(x) | (spread(y) << 1);
        // Both element sizes have the same four pipe bits at byte bits 8..11.
        const Word pipes = (((x ^ y) & 24) << 5) |
                           (((x ^ (y << 1)) & 64) << 4) |
                           ((((x << 1) ^ y) & 64) << 5);
        const Word within = texel_bytes == 1
            ? low | ((x & 8) << 3) | ((y & 16) << 3) | pipes |
              ((y & 64) << 6) | ((x & 64) << 7) | ((y & 128) << 7) | ((x & 128) << 8)
            : (low << 2) | pipes | ((y & 8) << 9) | ((x & 16) << 9) |
              ((y & 64) << 8) | ((x & 64) << 9);
        return block * 65536 + within;
    }
};

// GuestTextureResource.cpp and TextureTiling.cpp GetBlockLayout /
// FillTiledMipLayout. Single level, no mip tail, base array or metadata.
inline ScopedStorageArray scoped_storage_array(std::span<const Word> d) {
    if (d.size() != 8 || (d[1] & ~0xdff000ffu) || (d[2] & ~0x0fffcfffu) ||
        d[3] != 0xd1800204 || d[4] || d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_scoped_storage_array", 0};
    const Word format = (d[1] >> 20) & 511;
    if (format != 5 && format != 22) throw Error{"unsupported_scoped_storage_array", 0};
    const Address address = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
    if (!address || address % 65536)
        throw Error{"invalid_scoped_storage_base", 0, address, 0, "resource"};
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    const Word side = format == 5 ? 256 : 128;
    const Address bytes = Address((width + side - 1) / side) * ((height + side - 1) / side) * 65536;
    check_resource_range(address, bytes);
    return {address, std::size_t(bytes), width, height, 1, format == 5 ? 1u : 4u};
}
}
