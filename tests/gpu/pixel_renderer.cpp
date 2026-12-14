#include "pixel_renderer.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>

using namespace ps5::gpu;
using Pixel = std::array<uint8_t, 4>;

static void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

int main() try {
    PixelRenderer renderer;
    Word code[]{0xf0800f08, 0x00400200, 0xbf8c3f70,
                0x100404f0, 0x100606f0, 0x100808f0,
                0xf800180f, 0x05040302, 0xbf810000};
    constexpr Word pitch = 256;
    std::vector<uint8_t> pixels(pitch * 2, 0xcd), prior(pitch * 16, 0xa5), out;
    auto set = [](auto& bytes, Word i, Pixel pixel) {
        std::ranges::copy(pixel, bytes.begin() + i);
    };
    set(pixels, 0, {220,40,60,128});
    set(pixels, 4, {20,240,60,128});
    set(pixels, pitch, {20,40,220,128});
    set(pixels, pitch + 4, {254,254,254,128});
    constexpr Pixel clear{20,40,60,255};
    for (Word y = 0; y < 16; ++y)
        for (Word x = 0; x < 16; ++x) set(prior, pitch * y + x * 4, clear);
    ImageView src{0x1000, 2, 2, pitch, pixels}, dst{0x2000, 16, 16, pitch, prior};
    RasterState raster{0,0,16,16, 0,0,16,16, false};
    auto at = [&](Word x, Word y, Pixel expected) {
        check(out.size() == prior.size() &&
              std::equal(expected.begin(), expected.end(), out.begin() + pitch * y + x * 4),
              "unexpected target pixel");
    };
    auto draw = [&](unsigned translated, unsigned pipelines) {
        const int rc = renderer.draw(code, src, dst, raster, out);
        if (rc) return rc;
        check(renderer.translations() == translated && renderer.pipelines() == pipelines,
              "unexpected cache miss or reuse");
        check(out.size() == prior.size(), "wrong readback size");
        for (Word y = 0; y < 16; ++y)
            check(std::equal(prior.begin() + pitch*y + 64, prior.begin() + pitch*(y+1),
                             out.begin() + pitch*y + 64), "changed row padding");
        return 0;
    };
    if (int rc = draw(1, 1)) return rc;
    at(1, 1, {110,20,30,128});
    at(10, 1, {10,120,30,128});
    at(1, 10, {10,20,110,128});
    at(15, 15, clear);
    raster.source_over = true;
    if (int rc = draw(1, 2)) return rc;
    at(1, 1, {65,30,45,255});
    raster = {2,2,8,8, 3,2,2,2, false};
    set(pixels, 0, {100,40,60,128});
    src.address = 0x4000;
    if (int rc = draw(1, 2)) return rc;
    at(2, 2, clear);
    at(3, 2, {50,20,30,128});
    at(5, 2, clear);
    raster = {4,4,8,8, 0,0,16,16, false};
    code[3] = 0x100404f2; // red * 1.0
    if (int rc = draw(2, 3)) return rc;
    at(3, 2, clear);
    at(5, 5, {100,20,30,128});
    at(9, 4, {20,120,30,128});

    const auto before = out;
    auto reject = [&] {
        try {
            renderer.draw(code, src, dst, raster, out);
        } catch (const Error&) {
            check(out == before && renderer.pipelines() == 3, "published failed draw");
            return;
        }
        throw std::runtime_error("accepted invalid draw");
    };
    src.row_bytes = 4;
    reject();
    src.row_bytes = pitch;
    raster.scissor_width = 17;
    reject();
    raster.scissor_width = 16;
    code[1] = 0x00600200;
    reject();

    // Fill and wrap the four-library cache, then rebuild a shader whose
    // original code storage has been overwritten repeatedly.
    code[1] = 0x00400200;
    code[4] = 0x100606f2;
    if (int rc = draw(3, 4)) return rc;
    code[5] = 0x100808f2;
    if (int rc = draw(4, 5)) return rc;
    at(5, 5, {100,40,60,128});
    code[3] = 0x100404f0;
    if (int rc = draw(5, 6)) return rc;
    code[4] = 0x100606f0;
    code[5] = 0x100808f0;
    if (int rc = draw(6, 7)) return rc;
    at(5, 5, {50,20,30,128});
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
