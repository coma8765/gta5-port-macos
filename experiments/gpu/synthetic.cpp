#include "readback.hpp"
#include "samples.hpp"

using namespace ps5::gpu;

int synthetic_frame(bool half, DisplayFrame& frame) {
    constexpr uint8_t texels[]{220, 40, 60, 128, 20, 240, 60, 128,
                               20, 40, 220, 128, 255, 255, 255, 255};
    const Snapshot snapshots[]{{0x100002000, texels}};
    constexpr Word words[]{
        0xc0057600, 0, 0xff3c2814, 1, 0x2000, 1, 1,
        0xc0012d00, 3, 2,
        0xc0064900, 7, 0, 0, 0, 0, 0, 0
    };
    const auto state = decode_triangle({words, snapshots});
    const Word fragment[]{0x7e0002ff, half ? 0x3f000000u : 0x3f800000u, 0x020f0100};
    const auto pair = translate_pair(triangle_vertex, fragment);
    frame.variant = 'S';
    frame.fence = state.fence;
    frame.gain = pair.gain;
    // Reference RGB = round((128 * gain * texel + 127 * background) / 255).
    if (half) return check_draw(state, pair, {65, 30, 45, 255},
        {15, 80, 45, 255}, {15, 30, 85, 255}, frame.rgba);
    return check_draw(state, pair, {120, 40, 60, 255},
        {20, 140, 60, 255}, {20, 40, 140, 255}, frame.rgba);
}
