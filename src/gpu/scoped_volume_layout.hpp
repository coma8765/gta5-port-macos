#pragma once

#include "gpu/buffer_view.hpp"

namespace ps5::gpu {
// Single-mip R16 volume in SW_64KB_S. The footprint includes padding
// in all three dimensions. Only active texels have a public byte offset.
struct ScopedVolumeLayout {
    Address address;
    std::size_t bytes;
    Word width, height, depth;

    std::size_t offset(Word x, Word y, Word z) const {
        if (x >= width || y >= height || z >= depth)
            throw Error{"scoped_volume_coordinates", 0, address, bytes, "resource"};

        // AnyPS5 7251c7a8 TextureSwizzleEquations.hpp (0x109,2) and
        // TextureDetile.comp equationOffset. Byte bits start with 0,x0,z0,y0,
        // followed by z,y,x for each of coordinate bits 1 through 4.
        Word within = ((x & 1) << 1) | ((z & 1) << 2) | ((y & 1) << 3);
        for (Word i = 1; i <= 4; ++i) {
            const Word triplet = ((z >> i) & 1) | (((y >> i) & 1) << 1) | (((x >> i) & 1) << 2);
            within |= triplet << (3*i + 1);
        }
        const auto slab_row = std::size_t(z / 32) * ((height + 31) / 32) + y / 32;
        const auto block = slab_row * ((width + 31) / 32) + x / 32;
        return block * 65536 + within;
    }
};

// GuestTextureResource.cpp and TextureTiling.cpp ComputeThickLayout.
// One 32x32x32 block per 64 KiB. No mip tail, metadata or pipe/bank XOR.
namespace volume_detail {
inline ScopedVolumeLayout r16_layout(std::span<const Word> d, Word format, Word control) {
    if (d.size() != 8 || (d[1] & ~0xc00000ffu) != (format << 20) || (d[2] & ~0x0fffcfffu) ||
        d[3] != control || d[4] > 0x1fff || d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_scoped_volume_layout", 0};
    const Address address = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    const Word depth = 1 + d[4];
    const Address bytes = Address((width + 31) / 32) * ((height + 31) / 32) *
                          ((depth + 31) / 32) * 65536;
    if (!address || address % 65536)
        throw Error{"invalid_scoped_volume_base", 0, address, 0, "resource"};
    check_resource_range(address, bytes);
    return {address, std::size_t(bytes), width, height, depth};
}
}

// AnyPS5 7251c7a8 Graphics/src/TextureFormat.cpp. The writable R16_UINT
// view and sampled R16_SFLOAT (R,0,0,1) view share only the byte layout.
inline ScopedVolumeLayout scoped_volume_layout(std::span<const Word> d) {
    return volume_detail::r16_layout(d,11,0xa0900004);
}

inline ScopedVolumeLayout scoped_sampled_volume_layout(std::span<const Word> d) {
    return volume_detail::r16_layout(d,13,0xa0900204);
}
}
