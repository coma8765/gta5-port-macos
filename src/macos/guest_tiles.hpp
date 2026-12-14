#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <vector>

namespace ps5::macos {
// A snapshot of a single-sample, uncompressed VideoOut buffer, including
// complete tiles on the bottom edge. No guest pointers are dereferenced.
struct TiledFrame {
    uint64_t format;
    uint32_t tiling, width, height, pitch_pixels, dcc;
    uint64_t metadata;
    std::span<const uint8_t> pixels;
};

inline constexpr size_t tiled_frame_bytes = 30 * 17 * 65536;

namespace tile_detail {
// Within a 128x128 tile, each coordinate bit contributes an XOR to the
// byte address. Expand a basis by doubling the set of offsets per bit.
// X bits 0 and 1 select contiguous pixels, so copy four pixels at a time.
// Layout measurements and independently reported address equations:
// https://github.com/mihawk-99/PS5_Vulkan/blob/7f492b4c6f67a4e8c8c67a4272cfeef22abea9cc/docs/HARDWARE_FINDINGS.md#L27-L36
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceAgcDriver/Execution/src/DisplayBuffer.cpp#L37-L39
template<size_t N>
consteval auto expand(std::array<uint16_t, N> basis) {
    std::array<uint16_t, 1u << N> offsets{};
    size_t count = 1;
    for (auto delta : basis) {
        for (size_t i = 0; i < count; ++i)
            offsets[count + i] = offsets[i] ^ delta;
        count *= 2;
    }
    return offsets;
}
inline constexpr auto groups = expand<5>({0x0080, 0x0100, 0x2200, 0x0800, 0x8400});
inline constexpr auto rows = expand<7>({0x0010, 0x0020, 0x0040, 0x1100, 0x0200, 0x0400, 0x4800});
}

// The PS5 SDL driver uses packed ABGR8888 (RGBA bytes on little endian)
// for this tiled format. Preserve all four bytes for the linear RGBA path.
// https://github.com/ps5-payload-dev/SDL/blob/ee4c47dc0d617b3bc8f35108f9956baf228a1322/src/video/ps5/SDL_ps5video.c#L197-L245
// https://github.com/ps5-payload-dev/SDL/blob/ee4c47dc0d617b3bc8f35108f9956baf228a1322/src/video/ps5/SDL_ps5tilemap.c#L45-L71
inline std::vector<uint8_t> detile_rgba8(const TiledFrame& frame) {
    if (frame.format != 0x8000000022000000ULL || frame.tiling || frame.width != 3840 ||
        frame.height != 2160 || frame.pitch_pixels || frame.dcc || frame.metadata)
        throw std::runtime_error("unsupported_tiled_frame");
    if (frame.pixels.size() != tiled_frame_bytes)
        throw std::runtime_error("invalid_tiled_extent");

    std::vector<uint8_t> packed(3840 * 2160 * 4);
    auto* out = packed.data();
    for (size_t y = 0; y < 2160; ++y) {
        const auto row = tile_detail::rows[y % 128];
        for (size_t column = 0; column < 30; ++column) {
            const auto* tile = frame.pixels.data() + (y / 128 * 30 + column) * 65536;
            for (auto group : tile_detail::groups) {
                std::memcpy(out, tile + (row ^ group), 16);
                out += 16;
            }
        }
    }
    return packed;
}
}
