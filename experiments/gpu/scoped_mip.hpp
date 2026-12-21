#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <span>
#include <vector>

namespace ps5::gpu {
// AnyPS5 7251c7a8, libSceAgcDriver/Graphics/src/GuestTextureResource.cpp
// and TextureFormat.cpp. One 512x512 format-130 2D image, levels 0..9,
// Standard64KB without XOR, BGRA selectors and no metadata. This profile
// requires a zero address extension so the caller can use uint64_t(T0)<<8.
inline constexpr std::size_t scoped_mip_bytes = (16 + 4 + 1 + 1) * 65536;

inline bool scoped_mip_descriptor(std::span<const uint32_t> image) {
    return image.size() == 8 && image[0] && image[1] == 0xc8200000 &&
           image[2] == 0x007fc07f && image[3] == 0x90990f2e &&
           !image[4] && image[5] == 0x00700090 && !image[6] && !image[7];
}

inline std::vector<uint8_t> scoped_mip_level(std::span<const uint8_t> tiled, unsigned level) {
    if (tiled.size() != scoped_mip_bytes || level >= 10)
        throw std::runtime_error("invalid_scoped_mip_layout");

    // Graphics/src/TextureTiling.cpp, thin 64 KiB tail for 4-byte texels.
    // The tail shares block zero. Larger levels follow in reverse order.
    struct Placement { unsigned block, x, y; };
    constexpr Placement placement[] = {
        {6,0,0}, {2,0,0}, {1,0,0}, {0,64,0}, {0,0,64},
        {0,32,0}, {0,0,32}, {0,16,0}, {0,8,16}, {0,0,24}
    };
    const auto origin = placement[level];
    const unsigned side = 512u >> level;
    const unsigned pitch = (side + 127) / 128;
    std::vector<uint8_t> linear(side * side * 4);

    // Graphics/shaders/TextureDetile.comp, standardOffset + standard64Extra.
    // In a 128x128 block, each 4x8 microtile is row-major. Interleave
    // the remaining coordinate bits, starting and ending with an X bit.
    for (unsigned row = 0; row < side; ++row) {
        const unsigned y = origin.y + row;
        for (unsigned col = 0; col < side; ++col) {
            const unsigned x = origin.x + col;
            const unsigned block = origin.block + (y / 128) * pitch + x / 128;
            unsigned texel = (x & 3) | ((y & 7) << 2);
            for (unsigned bit = 2; bit <= 6; ++bit)
                texel |= ((x >> bit) & 1) << (2 * bit + 1);
            for (unsigned bit = 3; bit <= 6; ++bit)
                texel |= ((y >> bit) & 1) << (2 * bit);
            // The image view swaps R and B, so the stored bytes already
            // match BGRA8Unorm_sRGB. Filtering performs the sRGB decode.
            std::memcpy(linear.data() + (row * side + col) * 4,
                        tiled.data() + block * 65536 + texel * 4, 4);
        }
    }
    return linear;
}
} // namespace ps5::gpu
