#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <span>
#include <vector>

namespace ps5::gpu {
// AnyPS5 7251c7a8, libSceAgcDriver/Graphics/src/GuestTextureResource.cpp
// and TextureFormat.cpp. Format-130 2D, 512x512 or 512x256 levels 0..9,
// or 128x128 levels 0..7,
// Standard64KB without XOR, BGRA selectors and no metadata. This profile
// requires a zero address extension so the caller can use uint64_t(T0)<<8.
inline constexpr std::size_t scoped_mip_bytes = (16 + 4 + 1 + 1) * 65536;

inline constexpr std::size_t scoped_rect_mip_bytes = (8 + 2 + 1 + 1) * 65536;

inline constexpr std::size_t scoped_small_mip_bytes = 2 * 65536;

namespace mip_detail {
inline bool descriptor(std::span<const uint32_t> image, uint32_t dimensions) {
    return image.size() == 8 && image[0] && image[1] == 0xc8200000 &&
           image[2] == dimensions && image[3] == 0x90990f2e &&
           !image[4] && image[5] == 0x00700090 && !image[6] && !image[7];
}

}

inline bool scoped_mip_descriptor(std::span<const uint32_t> image) {
    return mip_detail::descriptor(image, 0x007fc07f);
}

inline bool scoped_rect_mip_descriptor(std::span<const uint32_t> image) {
    return mip_detail::descriptor(image, 0x003fc07f);
}

inline bool scoped_small_mip_descriptor(std::span<const uint32_t> image) {
    return image.size() == 8 && image[0] && image[1] == 0xc8200000 &&
           image[2] == 0x001fc01f && image[3] == 0x90970f2e &&
           !image[4] && image[5] == 0x00700070 && !image[6] && !image[7];
}

inline std::size_t scoped_mip_allocation(std::span<const uint32_t> image) {
    if (scoped_small_mip_descriptor(image)) return scoped_small_mip_bytes;
    if (scoped_rect_mip_descriptor(image)) return scoped_rect_mip_bytes;
    if (scoped_mip_descriptor(image)) return scoped_mip_bytes;
    return 0;
}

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
