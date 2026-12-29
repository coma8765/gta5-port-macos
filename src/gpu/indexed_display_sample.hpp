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

inline bool indexed_unit_image(std::span<const uint32_t,8> t) {
    return t[0] && t[1]==0x03800000 && !t[2] && t[3]==0x90100fac &&
           !t[4] && t[5]==0x700000 && !t[6] && !t[7];
}

struct IndexedDisplaySample {
    uint32_t width, height;
    std::vector<uint8_t> tiles;
};
}
