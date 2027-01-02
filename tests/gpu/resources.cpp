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
    MetalRenderer reference(MetalRenderer::Path::reference);
    Readback control{}, clear{};
    auto draw = [&](Pixel left, Pixel right, Pixel bottom, unsigned uploads, unsigned pipelines) {
        const auto state = decode_triangle({commands, texture});
        const auto pair = translate_pair(triangle_vertex, fragment);
        if (int rc = renderer.check_draw(state, pair, left, right, bottom, frame)) return rc;
        if (int rc = reference.render(state, pair, clear, control)) return rc;
        if (control != frame || reference.translations() || renderer.translations() != 1) {
            std::cerr << "translation_mismatch shaders=" << renderer.translations() << '\n';
            return 1;
        }
        if (renderer.uploads() != uploads || renderer.pipelines() != pipelines) {
            std::cerr << "unexpected_resource_counts fence=" << state.fence << '\n';
            return 1;
        }
        ++commands[11];
        return 0;
    };
    if (int rc = draw({65,30,45,255}, {15,80,45,255}, {15,30,85,255}, 1, 1)) return rc;

    auto exact = [&](unsigned x, unsigned y, Pixel expected) {
        for (unsigned c = 0; c < 4; ++c)
            if (frame[(readback_side*y+x)*4+c] != expected[c]) return false;
        return true;
    };
    if (!exact(4,4,{65,30,45,255}) || !exact(20,4,{15,80,45,255}) ||
        !exact(4,20,{15,30,85,255})) {
        std::cerr << "unexpected_half_gain_samples\n";
        return 1;
    }
    const auto cold = renderer.compile_ms();

    fragment[1] = 0x3f800000;
    if (int rc = draw({120,40,60,255}, {20,140,60,255}, {20,40,140,255}, 1, 1)) return rc;
    fragment[1] = 0x3f000000;

    // Same binding and program, new texel. No shader or pipeline rebuild.
    pixels[0] = 100;
    pixels[1] = 200;
    if (int rc = draw({35,70,45,255}, {15,80,45,255}, {15,30,85,255}, 2, 1)) return rc;
    if (renderer.compile_ms() != cold) return 1;

    commands[3] = 0;
    fragment[2] = 0x040f0100;
    if (int rc = draw({78,28,98,128}, {118,8,98,128}, {118,108,18,128}, 2, 2)) return rc;

    // A new binding with identical bytes still counts as a new resource.
    commands[4] += 16;
    texture[0].address += 16;
    commands[3] = 1;
    fragment[2] = 0x030f0100;
    if (int rc = draw({25,70,55,255}, {25,80,35,255}, {65,30,35,255}, 3, 2)) return rc;
    if (int rc = draw({25,70,55,255}, {25,80,35,255}, {65,30,35,255}, 3, 2)) return rc;

    // A different vertex program draws the opposite half. Revisit the
    // original program to distinguish a cache from a single last result.
    const Word opposite[]{0x01030101, 0x01030001, 0x01030100};
    const auto state = decode_triangle({commands, texture});
    const auto alternate = translate_pair(opposite, fragment);
    const auto previous = frame;
    if (int rc = reference.render(state, alternate, clear, control)) return rc;
    if (int rc = renderer.render(state, alternate, clear, frame)) return rc;
    // Independent coverage and sample checks for the opposite triangle.
    // The opaque white bottom-right texel is halved before blending.
    if (!exact(4,4,{20,40,60,255}) || !exact(28,8,{25,80,35,255}) ||
        !exact(8,28,{65,30,35,255}) || !exact(28,28,{128,128,128,255})) return 1;
    if (frame != control || frame == previous || renderer.translations() != 2 ||
        renderer.pipelines() != 3) return 1;
    auto compiled = renderer.compile_ms();
    if (int rc = renderer.render(state, translate_pair(triangle_vertex, fragment), clear, frame))
        return rc;
    if (frame != previous || renderer.compile_ms() != compiled) return 1;
    std::cout << "translated compile_ms=" << compiled << " draw_ms=" << renderer.draw_ms()
              << " reference_compile_ms=" << reference.compile_ms()
              << " reference_draw_ms=" << reference.draw_ms() << '\n';
    return 0;
} catch (const Error& error) {
    std::cerr << error.reason << " offset=" << error.offset << '\n';
    return 1;
}
