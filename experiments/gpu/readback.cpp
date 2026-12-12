#include "readback.hpp"
#include <cstdlib>
#include <iostream>

using namespace ps5::gpu;

int check_draw(const Triangle& state, const ShaderPair& pair, Pixel top_left,
               Pixel top_right, Pixel bottom_left, Readback& frame) {
    return MetalRenderer{}.check_draw(state, pair, top_left, top_right, bottom_left, frame);
}

int MetalRenderer::check_draw(const Triangle& state, const ShaderPair& pair, Pixel top_left,
                              Pixel top_right, Pixel bottom_left, Readback& frame) {
    constexpr unsigned side = readback_side;
    Readback clear{};
    if (int rc = render(state, pair, clear, frame)) return rc;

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
                    std::cerr << "pixel_mismatch gain=" << pair.gain << " x=" << x
                              << " y=" << y << " channel=" << c
                              << " clear=" << int(clear[i]) << " frame=" << int(frame[i])
                              << " expected=" << expected[c] << '\n';
                    return 1;
                }
            }
        }
    }
    std::cout << "synthetic Metal RGBA8 clear=" << side*side << " interior=" << interior
              << " fence=" << state.fence << " gain=" << pair.gain << '\n';
    return 0;
}
