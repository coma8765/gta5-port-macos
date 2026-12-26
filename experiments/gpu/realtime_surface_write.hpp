#pragma once

#include "gpu/guest_surface_write.hpp"

#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

namespace ps5::gpu {

struct RealtimeSurfaceWrite {
    TiledSurface surface;
    std::span<const uint8_t> linear;
    std::span<uint8_t> guest;
    std::span<const uint8_t> padding;
};

namespace realtime_detail {
template<Word PixelBytes, Word TileHeight>
const auto& tile_offsets() {
    constexpr Word tile_width = 128;
    constexpr Word block_pixels = 16 / PixelBytes;
    // Equation 27 repeats every 128 rows for both supported formats.
    // For RGBA16 this spans two tile rows due to the Y6 pipe XOR.
    static_assert((PixelBytes == 8 && TileHeight == 64) || (PixelBytes == 4 && TileHeight == 128));
    // The low four swizzle bits are the byte index within a 16-byte
    // block. The upper bits are identical for every pixel in the block.
    static const auto offsets = [] {
        std::array<std::array<uint16_t, tile_width / block_pixels>, 128> result{};
        constexpr auto format = PixelBytes == 8 ? TiledPixelFormat::rgba16_float : TiledPixelFormat::rgba8_unorm;
        constexpr TiledSurface tile{0, tile_width, TileHeight, 65536, format};
        for (Word y = 0; y < result.size(); ++y)
            for (Word block = 0; block < result[y].size(); ++block)
                result[y][block] = uint16_t(guest_surface_offset(tile, block * block_pixels, y));
        return result;
    }();

    return offsets;
}

// Inverse of tile_rows. Read only active pixels from the initial backing.
// The source and destination belong to separate, checked allocations.
template<Word PixelBytes, Word TileHeight>
void unpack_tiles(TiledSurface surface, std::span<const uint8_t> tiled, std::span<uint8_t> linear) {
    constexpr Word block = 16 / PixelBytes;
    const auto& offsets = tile_offsets<PixelBytes, TileHeight>();
    const auto pitch = surface.row_bytes();
    const uint8_t* source = tiled.data();
    for (Word top = 0; top < surface.height; top += TileHeight) {
        const auto rows = std::min(TileHeight, surface.height - top);
        for (Word left = 0; left < surface.width; left += 128) {
            const auto columns = std::min(128u, surface.width - left);
            for (Word y = 0; y < rows; ++y) {
                auto* row = linear.data() + size_t(top + y) * pitch + left * PixelBytes;
                for (Word b = 0; b < columns / block; ++b)
                    std::memcpy(row + b * 16, source + offsets[(top % 128) + y][b], 16);
                if (columns % block)
                    std::memcpy(row + columns / block * 16, source + offsets[(top % 128) + y][columns / block],
                                (columns % block) * PixelBytes);
            }
            source += 65536;
        }
    }
}

inline void unpack_attachment(TiledSurface surface, std::span<const uint8_t> tiled, std::span<uint8_t> linear) {
    if (surface.pixel_bytes() > 8 || surface != color_tiles(surface.address, surface.width, surface.height, surface.format) ||
        tiled.size() != surface.size || linear.size() != size_t(surface.row_bytes()) * surface.height)
        throw Error{"invalid_initial_attachment_extent", 0, surface.address, surface.size, "resource"};
    if (surface.pixel_bytes() == 8) unpack_tiles<8,64>(surface, tiled, linear);
    else unpack_tiles<4,128>(surface, tiled, linear);
}

template<Word PixelBytes, Word TileHeight>
void tile_rows(TiledSurface surface, std::span<const uint8_t> linear, std::span<uint8_t> guest,
               std::span<const uint8_t> padding_source, Word first_row, Word end_row) {
    constexpr Word tile_width = 128;
    constexpr Word block_bytes = 16;
    constexpr Word block_pixels = block_bytes / PixelBytes;
    const auto& offsets = tile_offsets<PixelBytes, TileHeight>();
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
                    std::memcpy(target + offsets[(top % 128) + y][block], source + block * block_bytes, block_bytes);
                if (edge_bytes)
                    std::memcpy(target + offsets[(top % 128) + y][blocks], source + blocks * block_bytes, edge_bytes);
            }
            target += 65536;
        }
    }
}


struct TileRows {
    const RealtimeSurfaceWrite& write;
    Word first, end;

    void run() const {
        const auto& [surface, linear, guest, padding] = write;
        if (surface.pixel_bytes() == 8) tile_rows<8, 64>(surface, linear, guest, padding, first, end);
        else tile_rows<4, 128>(surface, linear, guest, padding, first, end);
    }
};
}

// Destination allocations must be disjoint. Each job owns whole tile rows,
// including their padding. Join all jobs before publishing any of the bytes.
inline void write_realtime_guest_surfaces(std::span<const RealtimeSurfaceWrite> writes,
                                           bool parallel_small = false) {
    size_t bytes = 0;
    for (const auto& [surface, linear, guest, padding] : writes) {
        if (surface.pixel_bytes() > 8 || surface != color_tiles(surface.address, surface.width, surface.height, surface.format) ||
            guest.size() != surface.size || linear.size() != std::size_t(surface.row_bytes()) * surface.height ||
            (!padding.empty() && padding.size() != surface.size))
            throw Error{"invalid_guest_surface_write_extent", 0, surface.address, surface.size, "resource"};
        bytes += linear.size();
    }
#ifdef __APPLE__
    if (bytes >= (parallel_small ? 1u : 16u) * 1024 * 1024) {
        std::vector<realtime_detail::TileRows> jobs;
        for (const auto& write : writes) {
            const auto height = write.surface.height;
            const auto tile_height = write.surface.pixel_bytes() == 8 ? 64u : 128u;
            const size_t stride = ((size_t(write.surface.width) + 127) / 128) * 65536;
            // Group narrow strips to keep scheduling overhead small.
            const auto rows = std::max<size_t>(1, (1024 * 1024) / stride);
            const auto step = Word(rows * tile_height);
            for (Word first = 0; first < height; first += step)
                jobs.push_back({write, first, std::min(height, first + step)});
        }
        dispatch_apply_f(jobs.size(), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), jobs.data(),
            [](void* context, size_t index) {
                static_cast<const realtime_detail::TileRows*>(context)[index].run();
            });
        return;
    }
#endif
    for (const auto& write : writes)
        realtime_detail::TileRows{write, 0, write.surface.height}.run();
}

}
