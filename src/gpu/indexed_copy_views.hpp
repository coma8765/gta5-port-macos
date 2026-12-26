#pragma once

#include "gpu/submission.hpp"
#include "gpu/linear_color.hpp"
#include "gpu/tiled.hpp"
#include <optional>

namespace ps5::gpu {
struct IndexedCopyDestination {
    BufferRange color{};
    BufferRange keys{};
};

// Snapshot the whole backing of a recognized output T#. A dispatch can
// address only part of it. These ranges grant no write or clear authority.
inline std::optional<IndexedCopyDestination>
indexed_copy_destination(std::span<const Word,8> d) try {
    const Address base = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
    if (!base || (d[2] & ~0x0fffcfffu)) return std::nullopt;
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    const Word format = d[1] & ~0xc00000ffu;

    // AnyPS5 7251c7a8 GuestTextureResource.cpp and TextureTiling.cpp.
    // Linear RG16 shares the sampler's descriptor checks across PERF_MOD values.
    if (d[3] == 0x9000022c) {
        const auto image = linear_data_image(d);
        return IndexedCopyDestination{{image.address, image.bytes}, {}};
    }
    // Single-level non-array views, PERF_MOD=7 and no metadata.
    if (!d[4] && d[5] == 0x700000 && !d[6] && !d[7]) {
        if (format == (27u << 20) && d[3] == 0x91b0022c) {
            // RG16_UINT uses the same four-byte R64KBX blocks as RGBA8.
            return IndexedCopyDestination{{base, rgba_tiles(base, width, height).size}, {}};
        }
        if (format == (5u << 20) && d[3] == 0x90000204 && width % 256 == 0) {
            const auto bytes = std::size_t(width) * height; // Dense linear R8_UINT.
            check_resource_range(base, bytes);
            return IndexedCopyDestination{{base, bytes}, {}};
        }
        return std::nullopt;
    }

    // Format11_11_10UInt, R64KBX 2D array, mip 0 of 9, slices 0..5.
    if (format != (34u << 20) || width != 256 || height != 256 || d[3] != 0xd1b003ac ||
        d[4] != 5 || d[5] != 0x700080 || (d[6] & 0xffffff) != 0x6b0000)
        return std::nullopt;
    const Address keys = (Address(d[7]) << 16) | (Address(d[6] >> 24) << 8);
    if (!keys || keys % 4096) return std::nullopt;
    // FillTiledMipLayout stores one 64 KiB tail for levels 2..8, one
    // 128x128 block at level 1 and four at level 0. Each layer repeats
    // that chain. DccKeyCount(GuestTextureResource, guestBytes) uses
    // one byte per 256 color bytes for mipmapped arrays.
    const auto layer = 2 * 65536 + rgba_tiles(base, width, height).size;
    const auto bytes = 6 * layer;
    const auto key_bytes = bytes / 256;
    check_resource_range(base, bytes);
    check_resource_range(keys, key_bytes);
    if (keys < base + bytes && base < keys + key_bytes) return std::nullopt;
    return IndexedCopyDestination{{base, bytes}, {keys, key_bytes}};
} catch (const Error&) {
    return std::nullopt;
}
}
