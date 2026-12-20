#pragma once

#include "gpu/guest_surface_write.hpp"

#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

namespace ps5::gpu {

namespace realtime_detail {
template<Word PixelBytes, Word TileHeight>
void tile_rows(TiledSurface surface, std::span<const uint8_t> linear, std::span<uint8_t> guest,
               std::span<const uint8_t> padding_source, Word first_row, Word end_row) {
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
    const size_t tiles_per_row = (surface.width + tile_width - 1) / tile_width;
    auto* target = guest.data() + (first_row / TileHeight) * tiles_per_row * 65536;
    for (Word top = first_row; top < end_row; top += TileHeight) {
        const auto rows = std::min(TileHeight, surface.height - top);
        for (Word left = 0; left < surface.width; left += tile_width) {
            const auto columns = std::min(tile_width, surface.width - left);
            if (!padding_source.empty() && (rows != TileHeight || columns != tile_width))
                std::memcpy(target, padding_source.data() + (target - guest.data()), 65536);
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

template<Word PixelBytes, Word TileHeight>
void tile_surface(TiledSurface surface, std::span<const uint8_t> linear, std::span<uint8_t> guest,
                  std::span<const uint8_t> padding_source) {
#ifdef __APPLE__
    // A full 4K output is the large copy on the paused guest's critical
    // path. The two ranges own disjoint whole tile rows, including padding.
    const auto split = ((surface.height + TileHeight - 1) / TileHeight / 2) * TileHeight;
    if (!padding_source.empty() && linear.size() >= 16u * 1024 * 1024 && split) {
        struct TileJob {
            TiledSurface surface;
            std::span<const uint8_t> linear, padding_source;
            std::span<uint8_t> guest;
            Word split;
        } job{surface, linear, padding_source, guest, split};
        dispatch_apply_f(2, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &job,
            [](void* context, size_t part) {
                const auto& job = *static_cast<TileJob*>(context);
                tile_rows<PixelBytes, TileHeight>(job.surface, job.linear, job.guest, job.padding_source,
                    part ? job.split : 0, part ? job.surface.height : job.split);
            });
        return;
    }
#endif
    tile_rows<PixelBytes, TileHeight>(surface, linear, guest, padding_source, 0, surface.height);
}
}

// Same active-texel copy as write_guest_surface, with a bounded lookup
// table and one copy per contiguous swizzle block. If supplied, padding
// comes from the GPU fill of the same allocation. Only edge tiles need it.
inline void write_realtime_guest_surface(TiledSurface surface, std::span<const uint8_t> linear,
                                         std::span<uint8_t> guest,
                                         std::span<const uint8_t> padding_source = {}) {
    if (surface != color_tiles(surface.address, surface.width, surface.height, surface.format) ||
        guest.size() != surface.size || linear.size() != std::size_t(surface.row_bytes()) * surface.height ||
        (!padding_source.empty() && padding_source.size() != surface.size))
        throw Error{"invalid_guest_surface_write_extent", 0, surface.address, surface.size, "resource"};
    if (surface.pixel_bytes() == 8) realtime_detail::tile_surface<8, 64>(surface, linear, guest, padding_source);
    else realtime_detail::tile_surface<4, 128>(surface, linear, guest, padding_source);
}

}
