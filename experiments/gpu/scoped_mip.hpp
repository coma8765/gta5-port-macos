#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <span>
#include <vector>

#include "../../src/gpu/indexed_display_sample.hpp"

namespace ps5::gpu {
inline std::vector<uint8_t> scoped_mip_level(std::span<const uint8_t> tiled, unsigned level) {
    const bool rectangular = tiled.size() == scoped_rect_mip_bytes;
    const bool small = tiled.size() == scoped_small_mip_bytes;
    if ((!small && !rectangular && tiled.size() != scoped_mip_bytes) || level >= (small ? 8u : 10u))
        throw std::runtime_error("invalid_scoped_mip_layout");

    // Graphics/src/TextureTiling.cpp, thin 64 KiB tail for 4-byte texels.
    // The tail shares block zero. Larger levels follow in reverse order.
    struct Placement { unsigned block, x, y; };
    // The 64x128 tail threshold first fits at level 3 for either image.
    // Level 2 occupies one padded block. Level 1 takes two or four.
    const Placement placement[] = {
        {rectangular ? 4u : 6u,0,0}, {2,0,0}, {1,0,0}, {0,64,0}, {0,0,64},
        {0,32,0}, {0,0,32}, {0,16,0}, {0,8,16}, {0,0,24}
    };
    // The 128x128 chain is exactly the suffix of the square 512 chain.
    // It starts at block 1 and enters the shared tail at its level 1.
    if (small) level += 2;
    const auto origin = placement[level];
    const unsigned width = 512u >> level;
    const unsigned height = rectangular ? std::max(1u, width / 2) : width;
    const unsigned pitch = (width + 127) / 128;
    std::vector<uint8_t> linear(width * height * 4);

    // Graphics/shaders/TextureDetile.comp, standardOffset + standard64Extra.
    // In a 128x128 block, each 4x8 microtile is row-major. Interleave
    // the remaining coordinate bits, starting and ending with an X bit.
    for (unsigned row = 0; row < height; ++row) {
        const unsigned y = origin.y + row;
        for (unsigned col = 0; col < width; ++col) {
            const unsigned x = origin.x + col;
            const unsigned block = origin.block + (y / 128) * pitch + x / 128;
            unsigned texel = (x & 3) | ((y & 7) << 2);
            for (unsigned bit = 2; bit <= 6; ++bit)
                texel |= ((x >> bit) & 1) << (2 * bit + 1);
            for (unsigned bit = 3; bit <= 6; ++bit)
                texel |= ((y >> bit) & 1) << (2 * bit);
            // The image view swaps R and B, so the stored bytes already
            // match BGRA8Unorm_sRGB. Filtering performs the sRGB decode.
            std::memcpy(linear.data() + (row * width + col) * 4,
                        tiled.data() + block * 65536 + texel * 4, 4);
        }
    }
    return linear;
}
} // namespace ps5::gpu
