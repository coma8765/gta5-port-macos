#pragma once

#include "gpu/tiled.hpp"

#include <bit>
#include <cstring>

namespace ps5::gpu {

// GFX10 SW_64KB_R_X, single layer, without pipe/bank XOR. Equation 27
// for four-, eight- and sixteen-byte elements in AnyPS5 7251c7a8
// Graphics/include/TextureSwizzleEquations.hpp.
inline std::size_t guest_surface_offset(TiledSurface surface, Word x, Word y) {
    constexpr std::array<Word,16> masks4{
        0, 0, 1, 2, 0x1000, 0x2000, 0x4000, 4,
        0x08008008, 0x04010010, 0x02020040, 0x01040020,
        0x8000, 0x10, 0x40000, 0x40};
    constexpr std::array<Word,16> masks8{
        0, 0, 0, 1, 0x1000, 2, 4, 0x2000,
        0x08008008, 0x04010010, 0x02020040, 0x01040020,
        0x4000, 8, 0x10000, 0x40};
    constexpr std::array<Word,16> masks16{
        0, 0, 0, 0, 1, 0x1000, 2, 0x2000,
        0x08008008, 0x04010010, 0x02020040, 0x01040020,
        0x4000, 4, 0x8000, 0x10};
    const auto wide = surface.pixel_bytes() == 16;
    const auto& masks = wide ? masks16 : surface.pixel_bytes() == 8 ? masks8 : masks4;
    const Word w = surface.tile_width(), h = surface.tile_height();
    // TextureDetile.comp passes absolute coordinates to equationOffset.
    // For 16-byte elements x6 and y6..8 affect XOR across tile boundaries.
    const Word coordinate = wide ? ((x & 4095u) | ((y & 4095u) << 12))
                                 : ((x & (w-1)) | ((y & (h-1)) << 12));
    Word offset = 0;
    for (unsigned bit = 0; bit < masks.size(); ++bit)
        offset |= (std::popcount(coordinate & masks[bit]) & 1u) << bit;
    return (std::size_t(y / h) * ((surface.width+w-1)/w) + x/w) * 65536 + offset;
}

// Write only active texels. Caller supplies the whole initialized allocation
// from the most recent full fill, including bytes outside active geometry.
inline void write_guest_surface(TiledSurface surface, std::span<const uint8_t> linear,
                                std::span<uint8_t> guest) {
    if (surface != color_tiles(surface.address, surface.width, surface.height, surface.format) ||
        guest.size() != surface.size || linear.size() != std::size_t(surface.row_bytes()) * surface.height)
        throw Error{"invalid_guest_surface_write_extent", 0, surface.address, surface.size, "resource"};
    const auto pixel_bytes = surface.pixel_bytes();
    for (Word y = 0; y < surface.height; ++y)
        for (Word x = 0; x < surface.width; ++x)
            std::memcpy(guest.data() + guest_surface_offset(surface, x, y),
                        linear.data() + std::size_t(y) * surface.row_bytes() + x * pixel_bytes, pixel_bytes);
}

}
