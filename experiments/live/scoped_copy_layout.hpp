#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8, Graphics/src/{GuestTextureResource,TextureFormat,
// TextureTiling}.cpp. Single mip, thin Standard64KB, no pipe/bank XOR.
// Addresses are relative to the view's first accessible array slice.
struct ScopedCopyLayout {
    uint64_t address;
    size_t footprint, slice_pitch;
    uint32_t width, height, layers, pixel_bytes, format;

    size_t offset(uint32_t x, uint32_t y, uint32_t slice = 0) const {
        if (x >= width || y >= height || slice >= layers)
            throw std::runtime_error("scoped_copy_coordinates");
        // Graphics/shaders/TextureDetile.comp standardOffset and
        // standard64Extra. Spread up to five bits into even bit positions.
        auto spread = [](uint32_t bits) {
            bits = (bits | (bits << 4)) & 0x10fu;
            bits = (bits | (bits << 2)) & 0x133u;
            return (bits | (bits << 1)) & 0x155u;
        };
        const bool rgba = format == 75;
        const uint32_t block_width = rgba ? 64 : 256;
        const uint32_t block_height = rgba ? 64 : 128;
        const auto pitch = (width + block_width - 1) / block_width;
        const auto block = (y / block_height) * pitch + x / block_width;
        x %= block_width;
        y %= block_height;
        // RGBA32: y0 y1 x0 x1 then alternate y2 x2 ... y5 x5.
        // R16: x0 x1 x2 y0 y1 y2 then alternate x3 y3 ... x7.
        const auto within = rgba
            ? ((y & 3) << 4) | ((x & 3) << 6) | (spread(y >> 2) << 8) | (spread(x >> 2) << 9)
            : ((x & 7) << 1) | ((y & 7) << 4) | (spread(x >> 3) << 7) | (spread(y >> 3) << 8);
        return slice * slice_pitch + size_t(block) * 65536 + within;
    }
};

inline ScopedCopyLayout scoped_copy_layout(std::span<const uint32_t> image) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_copy_layout");
    };
    require(image.size() == 8);
    const auto base = (uint64_t(image[0]) << 8) | (uint64_t(image[1] & 255) << 40);
    const auto format = (image[1] >> 20) & 511;
    const bool rgba = format == 75; // RGBA32_UINT or R16_UINT, canonical selectors only.
    require(base && !(base & 65535) && (rgba || format == 11) &&
            !(image[1] & ~0xdff000ffu) && !(image[2] & ~0x0fffcfffu) &&
            (image[3] & 0x0fffffffu) == (rgba ? 0x00900facu : 0x00900204u) &&
            !(image[4] & ~0x1fff1fffu) && !(image[5] & ~0x00700000u) && !image[6] && !image[7]);
    const auto type = image[3] >> 28;
    const auto first = image[4] >> 16;
    const auto last = image[4] & 0x1fffu;
    require((type == 9 && !image[4]) || (type == 13 && first <= last));
    const auto width = 1 + (image[1] >> 30) + ((image[2] & 4095) << 2);
    const auto height = 1 + (image[2] >> 14);
    const auto columns = rgba ? (width + 63) / 64 : (width + 255) / 256;
    const auto rows = rgba ? (height + 63) / 64 : (height + 127) / 128;
    // At most 2^32 bytes per slice and 2^13 layers. Check the exclusive
    // end of the allocation before narrowing to the requested view.
    const auto pitch = size_t{65536} * columns * rows;
    static_assert(sizeof(size_t) >= 8);
    require(pitch * (last + 1) <= (uint64_t{1} << 48) - base);
    const auto layers = last - first + 1;
    return {base + pitch * first, pitch * layers, pitch, width, height, layers, rgba ? 16u : 2u, format};
}
}
