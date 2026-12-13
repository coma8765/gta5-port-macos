#include "macos/guest_surface.hpp"

#include <algorithm>
#include <string_view>

using namespace ps5::macos;

namespace {
void reject(const TiledFrame& frame, std::string_view reason) {
    try {
        detile_rgba8(frame);
    } catch (const std::runtime_error& error) {
        if (error.what() == reason) return;
        throw;
    }
    throw std::runtime_error("accepted unsupported tiled input");
}
}

int main() {
    static_assert(tiled_frame_bytes == 33423360);
    std::vector<uint8_t> source(tiled_frame_bytes + 1);
    TiledFrame frame{0x8000000022000000ULL, 0, 3840, 2160, 0, 0, 0,
                     std::span(source).first(tiled_frame_bytes)};
    auto unsupported = [&](auto field) {
        auto bad = frame;
        ++(bad.*field);
        reject(bad, "unsupported_tiled_frame");
    };
    unsupported(&TiledFrame::format);
    unsupported(&TiledFrame::tiling);
    unsupported(&TiledFrame::width);
    unsupported(&TiledFrame::height);
    unsupported(&TiledFrame::pitch_pixels);
    unsupported(&TiledFrame::dcc);
    unsupported(&TiledFrame::metadata);
    auto bad = frame;
    for (auto length : std::array<size_t, 4>{0, 33177600, tiled_frame_bytes - 1, tiled_frame_bytes + 1}) {
        bad.pixels = std::span(source).first(length);
        reject(bad, "invalid_tiled_extent");
    }

    std::vector<uint8_t> expected(33177600);
    uint8_t tag = 0;
    auto mark = [&](size_t x, size_t y, size_t offset) {
        const std::array<uint8_t, 4> rgba{++tag, 0x43, 0xa1, 0xfe};
        std::copy(rgba.begin(), rgba.end(), source.data() + offset);
        std::copy(rgba.begin(), rgba.end(), expected.data() + (y * 3840 + x) * 4);
    };
    // Published hardware sample offsets within one tile, excluding mip bases.
    // https://github.com/mihawk-99/PS5_Vulkan/blob/7f492b4c6f67a4e8c8c67a4272cfeef22abea9cc/docs/HARDWARE_FINDINGS.md#L924-L945
    mark(7, 7, 0xfc);
    mark(15, 15, 0x10fc);
    mark(31, 31, 0x30fc);
    mark(63, 63, 0x3cfc);
    mark(127, 127, 0xf0fc);
    // Independent axis and block boundary examples. Our row has 30 blocks.
    // https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceAgcDriver/tests/ColorTargetLayout.cpp#L49-L54
    mark(0, 0, 0);
    mark(1, 0, 4);
    mark(0, 1, 16);
    mark(16, 0, 0x2200);
    mark(0, 8, 0x1100);
    mark(128, 0, 65536);
    mark(0, 128, 30 * 65536);

    // Last visible pixel, last stored word and first padded row are distinct.
    constexpr size_t last = 509 * 65536;
    mark(3839, 2159, last + 0xf2fc);
    mark(3799, 2127, tiled_frame_bytes - 4);
    source[last + 0x4e00] = 0xff; // (3712, 2160)
    source[last + 0xf0fc] = 0xff; // (3839, 2175)
    source.back() = 0xff;
    const GuestSurface detached(frame);
    std::fill(source.begin(), source.end(), 0);
    const auto linear = detached.frame();
    if (linear.format != PixelFormat::rgba8 || linear.width != 3840 || linear.height != 2160 ||
        linear.pitch_bytes != 15360 || !std::ranges::equal(linear.pixels, expected))
        throw std::runtime_error("incorrect RGBA bytes, tile addressing or padding");
}
