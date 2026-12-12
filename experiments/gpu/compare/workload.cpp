#include "workload.hpp"
#include <cstdlib>
#include <iostream>

using namespace ps5::gpu;

namespace {
constexpr Pixel background{20, 40, 60, 255};
constexpr unsigned side = readback_side;

template<class Expected>
bool check(const Readback& frame, Expected expected, bool clear = false) {
    for (unsigned y = 0; y < side; ++y) {
        for (unsigned x = 0; x < side; ++x) {
            // The diagonal's edge fill convention is irrelevant to the clear.
            if (!clear && x + y + 1 == side) continue;
            const int tolerance = !clear && x + y + 1 < side ? 1 : 0;
            for (unsigned c = 0; c < 4; ++c) {
                int actual = frame[(y * side + x) * 4 + c];
                int reference = expected(x, y, c);
                if (std::abs(actual - reference) > tolerance) {
                    std::cerr << (clear ? "clear" : "frame") << "_mismatch x=" << x
                              << " y=" << y << " channel=" << c << " actual=" << actual
                              << " expected=" << reference << '\n';
                    return false;
                }
            }
        }
    }
    return true;
}
}

Workload workload(unsigned index) {
    // Reference colors use the original synthetic draw and resource-test vectors.
    // Keep them independent of both shader translation and host blending.
    struct Case {
        Word gain, sample, blend, address;
        Pixel left, right, bottom;
    };
    static constexpr Case cases[]{
        {0x3f800000, 0x020f0100, 1, 0x2000, {120,40,60,255}, {20,140,60,255}, {20,40,140,255}},
        {0x3f000000, 0x020f0100, 1, 0x2000, {65,30,45,255}, {15,80,45,255}, {15,30,85,255}},
        {0x3f000000, 0x040f0100, 0, 0x2000, {78,28,98,128}, {118,8,98,128}, {118,108,18,128}},
        {0x3f000000, 0x030f0100, 1, 0x2010, {25,70,55,255}, {25,80,35,255}, {65,30,35,255}},
    };
    const auto variant = index % std::size(cases);
    const auto& test = cases[variant];
    uint8_t pixels[]{220,40,60,128, 20,240,60,128, 20,40,220,128, 255,255,255,255};
    if (variant >= 2) {
        pixels[0] = 100;
        pixels[1] = 200;
    }
    const Snapshot texture[]{{0x100000000ULL + test.address, pixels}};
    const Word commands[]{0xc0057600, 0, 0xff3c2814, test.blend, test.address, 1, 1,
                          0xc0012d00, 3, 2, 0xc0064900, index + 1, 0, 0, 0, 0, 0, 0};
    const Word fragment[]{0x7e0002ff, test.gain, test.sample};
    return {decode_triangle({commands, texture}), translate_pair(triangle_vertex, fragment),
            test.left, test.right, test.bottom};
}

bool validate(const Workload& test, const Readback& clear, const Readback& frame) {
    if (!check(clear, [](unsigned, unsigned, unsigned c) { return background[c]; }, true)) return false;
    return check(frame, [&](unsigned x, unsigned y, unsigned c) {
        if (x + y + 1 > side) return background[c];
        if (x >= side / 2) return test.top_right[c];
        if (y >= side / 2) return test.bottom_left[c];
        return test.top_left[c];
    });
}

bool equivalent(const Readback& metal, const Readback& vulkan) {
    return check(vulkan, [&](unsigned x, unsigned y, unsigned c) {
        return metal[(y * side + x) * 4 + c];
    });
}
