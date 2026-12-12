#include "gpu/commands.hpp"
#include <cstdlib>
#include <iostream>

using namespace ps5::gpu;

int render(const Triangle& state, unsigned side, std::span<uint8_t> clear,
           std::span<uint8_t> frame);

int main() try {
    constexpr unsigned side = 32;
    constexpr uint8_t texels[]{220, 40, 60, 128, 20, 240, 60, 128,
                               20, 40, 220, 128, 255, 255, 255, 255};
    const Snapshot snapshots[]{{0x100002000, texels}};
    constexpr Word words[]{
        0xc0057600, 0, 0xff3c2814, 1, 0x2000, 1, 1,
        0xc0012d00, 3, 2,
        0xc0064900, 7, 0, 0, 0, 0, 0, 0
    };
    auto state = decode_triangle({words, snapshots});
    std::array<uint8_t, side*side*4> clear{}, frame{};
    if (int rc = render(state, side, clear, frame)) return rc;

    // Top-left right triangle. Skip the diagonal to avoid edge tie rules.
    // Independent source-over expectations for the three visible texels.
    using Pixel = std::array<int, 4>;
    constexpr Pixel background{20, 40, 60, 255};
    unsigned interior = 0;
    for (unsigned y = 0; y < side; ++y) {
        for (unsigned x = 0; x < side; ++x) {
            bool inside = x + y + 1 < side;
            Pixel expected = background;
            if (inside) {
                ++interior;
                expected = x >= 16 ? Pixel{20, 140, 60, 255} :
                           y >= 16 ? Pixel{20, 40, 140, 255} : Pixel{120, 40, 60, 255};
            }
            for (unsigned c = 0; c < 4; ++c) {
                auto i = (side*y+x)*4+c;
                if (clear[i] != background[c] || (x+y+1 != side &&
                    std::abs(frame[i] - expected[c]) > (inside ? 1 : 0))) {
                    std::cerr << "pixel_mismatch x=" << x << " y=" << y << " channel=" << c
                              << " clear=" << int(clear[i]) << " frame=" << int(frame[i])
                              << " expected=" << expected[c] << '\n';
                    return 1;
                }
            }
        }
    }
    std::cout << "synthetic Metal RGBA8 clear=" << side*side << " interior=" << interior
              << " fence=" << state.fence << '\n';
    return 0;
} catch (const Error& error) {
    std::cerr << error.reason << " offset=" << error.offset << '\n';
    return 1;
}
