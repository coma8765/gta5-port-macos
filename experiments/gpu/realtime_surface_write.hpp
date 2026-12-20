#pragma once

#include "gpu/guest_surface_write.hpp"

namespace ps5::gpu {

namespace realtime_detail {
template<Word PixelBytes, Word TileHeight>
void tile_rows(TiledSurface surface, std::span<const uint8_t> linear, std::span<uint8_t> guest) {
    constexpr Word tile_width = 128;
    constexpr Word block_bytes = 16;
    constexpr Word block_pixels = block_bytes / PixelBytes;
    // The low four swizzle bits are the byte index within a 16-byte
    // block. The upper bits are identical for every pixel in the block.
    static const auto offsets = [] {
        std::array<std::array<uint16_t, tile_width / block_pixels>, TileHeight> result{};
        constexpr auto format = PixelBytes == 8 ? TiledPixelFormat::rgba16_float : TiledPixelFormat::rgba8_unorm;
        constexpr TiledSurface tile{0, tile_width, TileHeight, 65536, format};
        for (Word y = 0; y < TileHeight; ++y)
            for (Word block = 0; block < result[y].size(); ++block)
                result[y][block] = uint16_t(guest_surface_offset(tile, block * block_pixels, y));
        return result;
    }();

    const auto pitch = surface.row_bytes();
    auto* target = guest.data();
    for (Word top = 0; top < surface.height; top += TileHeight) {
        const auto rows = std::min(TileHeight, surface.height - top);
        for (Word left = 0; left < surface.width; left += tile_width) {
            const auto columns = std::min(tile_width, surface.width - left);
            const auto blocks = columns / block_pixels;
            const auto edge_bytes = columns % block_pixels * PixelBytes;
            for (Word y = 0; y < rows; ++y) {
                const auto* source = linear.data() + std::size_t(top + y) * pitch + left * PixelBytes;
                for (Word block = 0; block < blocks; ++block)
                    std::memcpy(target + offsets[y][block], source + block * block_bytes, block_bytes);
                if (edge_bytes)
                    std::memcpy(target + offsets[y][blocks], source + blocks * block_bytes, edge_bytes);
            }
            target += 65536;
        }
    }
}
}

// Same active-texel copy as write_guest_surface, with a bounded lookup
// table and one copy per contiguous swizzle block. Padding stays unchanged.
inline void write_realtime_guest_surface(TiledSurface surface, std::span<const uint8_t> linear,
                                         std::span<uint8_t> guest) {
    if (surface != color_tiles(surface.address, surface.width, surface.height, surface.format) ||
        guest.size() != surface.size || linear.size() != std::size_t(surface.row_bytes()) * surface.height)
        throw Error{"invalid_guest_surface_write_extent", 0, surface.address, surface.size, "resource"};
    if (surface.pixel_bytes() == 8) realtime_detail::tile_rows<8, 64>(surface, linear, guest);
    else realtime_detail::tile_rows<4, 128>(surface, linear, guest);
}

}
