#include "observed_batch.hpp"
#include "observed_fixture.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;
using Pixel = std::array<uint8_t,4>;

void check(bool pass, const char* reason) {
    if (!pass) throw std::runtime_error(reason);
}

int mixed_masks() {
    constexpr Word width = 64, height = 8, pitch = 4 * width;
    // White times RGBA8 vertex color produces (180,100,44,128).
    // Adding RGB scaled by 128/255 contributes (90,50,22). R and G
    // saturate, B does not. Only the upper half saturates alpha.
    constexpr Pixel color{180,100,44,128};
    struct Record { float x, y, u, v; Pixel rgba; };
    const Record tl{0,0,0,0,color}, tr{width,0,0,0,color};
    const Record bl{0,height,0,0,color}, br{width,height,0,0,color};
    const auto records = std::bit_cast<std::array<uint8_t,120>>(std::array{tl,tr,bl,tr,br,bl});
    std::vector<uint8_t> source(pitch * height, 255), target, pixels;
    for (Word y = 0; y < height; ++y)
        for (Word x = 0; x < width; ++x)
            target.insert(target.end(), {200,230,180,uint8_t(y < 4 ? 190 : 32)});
    const BatchImage images[]{{1,width,height,pitch,source}, {2,width,height,pitch,target}};
    const RasterState strip{0,0,width,height,0,0,8,height,BlendMode::disabled,6};
    const BatchDraw draw{1,2,batch_shaders::vertex,batch_shaders::mask,records,strip,
                         PrimitiveRoute::interpolated,{width,height},{width,height}};
    check(draw.write_mask == 15, "default write mask");
    std::array<BatchDraw,8> work;
    work.fill(draw);
    BatchRenderer renderer;
    // Four distinct states share a library. Each occurs twice on the
    // cold path, then move every strip to a different cached state.
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (unsigned i = 0; i < work.size(); ++i) {
            const auto variant = (i + pass) % 4;
            work[i].raster.left = 8 * i;
            work[i].raster.blend = variant >= 2 ? BlendMode::additive : BlendMode::disabled;
            work[i].write_mask = variant % 2 ? 14 : 15;
        }
        if (int rc = renderer.run(images, work, 2, pixels)) return rc;
        check(pixels.size() == target.size(), "wrong readback extent");
        for (Word y = 0; y < height; ++y) {
            const auto alpha = uint8_t(y < 4 ? 255 : 160);
            const Pixel expected[]{color, {200,100,44,128}, {255,255,202,alpha}, {200,255,202,alpha}};
            for (Word x = 0; x < width; ++x) {
                const auto& value = expected[(x/8 + pass) % 4];
                check(std::equal(value.begin(), value.end(), pixels.begin()+pitch*y+4*x),
                      "wrong additive blend, preserved red or pipeline switch");
            }
        }
        const auto stats = renderer.stats();
        check(stats.translations == 1 && stats.render_pipelines == 4 &&
              stats.render_hits == 4 + 8 * pass && stats.textures == 2, "attachment cache mismatch");
    }
    const auto before = pixels;
    for (Word bad : {0u, 1u, 7u, 13u, 0x1eu, 0x1fu, ~0u}) {
        work.back().write_mask = bad;
        try {
            renderer.run(images, work, 2, pixels);
        } catch (const Error& e) {
            check(e.offset == work.size()-1 && std::string_view(e.reason) == "unsupported_color_mask",
                  "wrong attachment rejection");
            check(pixels == before && renderer.pipelines() == 4 && renderer.stats().render_hits == 20,
                  "invalid attachment changed published result or cache");
            continue;
        }
        throw std::runtime_error("invalid write mask accepted");
    }
    return 0;
}

int observed_masks() {
    BatchRenderer renderer;
    std::vector<uint8_t> pixels;
    // Opaque red over blue. The target's red starts at zero. Additive
    // blending preserves its blue, while replacement writes zero blue.
    for (Word mask : {14u,15u,14u}) for (bool additive : {false, true}) {
        auto capture = observed_fixture(false, mask);
        if (additive) {
            auto table = std::ranges::find(capture.resources, 0x37000, &Resource::address);
            check(table != capture.resources.end(), "missing final CX table");
            const Word control = 0x61010104;
            for (size_t i = 0; i < table->bytes.size(); i += 8) {
                Word reg;
                std::memcpy(&reg, table->bytes.data()+i, sizeof(reg));
                if (reg == 0x1e0) std::memcpy(table->bytes.data()+i+4, &control, sizeof(control));
            }
        }
        const ObservedBatch batch(capture);
        if (int rc = batch.run(renderer, pixels)) return rc;
        check(pixels.size() == 320*180*4, "observed extent");
        for (size_t i = 0; i < pixels.size(); i += 4) {
            const Pixel expected{uint8_t(mask == 15 ? 255 : 0),0,uint8_t(additive ? 255 : 0),255};
            check(std::equal(expected.begin(), expected.end(), pixels.begin()+i), "observed red mask");
        }
    }
    check(renderer.translations() == 2 && renderer.pipelines() == 6, "observed attachment reuse");
    try {
        const ObservedBatch bad(observed_fixture(false, 15, 14));
    } catch (const Error& e) {
        check(std::string_view(e.reason) == "unsupported_color_mask", "invalid CB_SHADER_MASK diagnostic");
        return 0;
    }
    throw std::runtime_error("partial shader export accepted");
}
}

int main() try {
    if (int rc = mixed_masks()) return rc;
    return observed_masks();
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
