#include "readback.hpp"

#include <iostream>

using namespace ps5::gpu;

int main() try {
    Word commands[]{0xc0057600, 0, 0xff3c2814, 1, 0x2000, 1, 1,
                    0xc0012d00, 3, 2, 0xc0064900, 1, 0, 0, 0, 0, 0, 0};
    uint8_t pixels[]{220, 40, 60, 128, 20, 240, 60, 128,
                     20, 40, 220, 128, 255, 255, 255, 255};
    Snapshot texture[]{{0x100002000, pixels}};
    Word fragment[]{0x7e0002ff, 0x3f000000, 0x020f0100};
    Readback frame{};
    MetalRenderer renderer;
    auto draw = [&](Pixel left, Pixel right, Pixel bottom, unsigned uploads, unsigned pipelines) {
        const auto state = decode_triangle({commands, texture});
        const auto pair = translate_pair(triangle_vertex, fragment);
        if (int rc = renderer.check_draw(state, pair, left, right, bottom, frame)) return rc;
        if (renderer.uploads() != uploads || renderer.pipelines() != pipelines) {
            std::cerr << "unexpected_resource_counts fence=" << state.fence << '\n';
            return 1;
        }
        ++commands[11];
        return 0;
    };
    if (int rc = draw({65,30,45,255}, {15,80,45,255}, {15,30,85,255}, 1, 1)) return rc;

    // Change content without rebinding. Invert before applying 0.5 gain.
    pixels[0] = 100;
    pixels[1] = 200;
    commands[3] = 0;
    fragment[2] = 0x040f0100;
    if (int rc = draw({78,28,98,128}, {118,8,98,128}, {118,108,18,128}, 2, 2)) return rc;

    // A new binding with identical bytes still counts as a new resource.
    commands[4] += 16;
    texture[0].address += 16;
    commands[3] = 1;
    fragment[2] = 0x030f0100;
    if (int rc = draw({25,70,55,255}, {25,80,35,255}, {65,30,35,255}, 3, 2)) return rc;
    return draw({25,70,55,255}, {25,80,35,255}, {65,30,35,255}, 3, 2);
} catch (const Error& error) {
    std::cerr << error.reason << " offset=" << error.offset << '\n';
    return 1;
}
