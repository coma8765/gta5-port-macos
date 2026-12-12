#include "gpu/commands.hpp"
#include <cstdlib>
#include <iostream>

using namespace ps5::gpu;

int render(const Triangle& state, float gain, unsigned side, std::span<uint8_t> clear,
           std::span<uint8_t> frame);

using Pixel = std::array<int, 4>;

static int check_draw(const Triangle& state, Word literal, Pixel top_left,
                      Pixel top_right, Pixel bottom_left) {
    constexpr unsigned side = 32;
    const Word code[]{0x7e0002ff, literal}; // V_MOV_B32 v0, literal
    const float gain = fragment_gain(code);
    std::array<uint8_t, side*side*4> clear{}, frame{};
    if (int rc = render(state, gain, side, clear, frame)) return rc;

    // Top-left right triangle. Skip the diagonal to avoid edge tie rules.
    constexpr Pixel background{20, 40, 60, 255};
    unsigned interior = 0;
    for (unsigned y = 0; y < side; ++y) {
        for (unsigned x = 0; x < side; ++x) {
            bool inside = x + y + 1 < side;
            Pixel expected = background;
            if (inside) {
                ++interior;
                expected = x >= side/2 ? top_right : y >= side/2 ? bottom_left : top_left;
            }
            for (unsigned c = 0; c < 4; ++c) {
                auto i = (side*y+x)*4+c;
                if (clear[i] != background[c] || (x+y+1 != side &&
                    std::abs(frame[i] - expected[c]) > (inside ? 1 : 0))) {
                    std::cerr << "pixel_mismatch gain=" << gain << " x=" << x
                              << " y=" << y << " channel=" << c
                              << " clear=" << int(clear[i]) << " frame=" << int(frame[i])
                              << " expected=" << expected[c] << '\n';
                    return 1;
                }
            }
        }
    }
    std::cout << "synthetic Metal RGBA8 clear=" << side*side << " interior=" << interior
              << " fence=" << state.fence << " gain=" << gain << '\n';
    return 0;
}

int main() try {
    constexpr uint8_t texels[]{220, 40, 60, 128, 20, 240, 60, 128,
                               20, 40, 220, 128, 255, 255, 255, 255};
    const Snapshot snapshots[]{{0x100002000, texels}};
    constexpr Word words[]{
        0xc0057600, 0, 0xff3c2814, 1, 0x2000, 1, 1,
        0xc0012d00, 3, 2,
        0xc0064900, 7, 0, 0, 0, 0, 0, 0
    };
    const auto state = decode_triangle({words, snapshots});
    // Reference RGB = round((128 * gain * texel + 127 * background) / 255).
    if (int rc = check_draw(state, 0x3f800000, {120, 40, 60, 255},
                            {20, 140, 60, 255}, {20, 40, 140, 255})) return rc;
    return check_draw(state, 0x3f000000, {65, 30, 45, 255},
                      {15, 80, 45, 255}, {15, 30, 85, 255});
} catch (const Error& error) {
    std::cerr << error.reason << " offset=" << error.offset << '\n';
    return 1;
}
