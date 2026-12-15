#include "batch_renderer.hpp"
#include "batch_shaders.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <iostream>
#include <limits>
#include <numbers>
#include <stdexcept>

using namespace ps5::gpu;

namespace {
using namespace batch_shaders;
using Pixel = std::array<uint8_t, 4>;
constexpr Word width = 64, height = 8, pitch = width*4;
constexpr Address clear_address = 0x30000;
constexpr Pixel cyan{0,255,255,255}, red{200,60,100,128}, prior{40,20,60,100};

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

FillBatch clear(Pixel color, bool uniform = true) {
    // The full overwrite includes padding beyond the visible image.
    constexpr Word pc = 0x10000, records = 256;
    const auto value = std::bit_cast<Word>(color);
    SubmissionCapture capture{Origin::generated, 1, 1, 0x4000};
    capture.commands = {0x50000, {
        0xc0001200, 0, 0xc004105c, 1, 0, 1, 0, 0,
        0xc0037600, 0x207, 64, 1, 1, 0xc0027600, 0x20c, pc >> 8, 0,
        0xc0027600, 0x212, 0x402c0041, 0x90,
        0xc0087600, 0x240, clear_address, 0x100000, records, 0x4bfac,
        value, value, value, uniform ? value : ~value,
        0xc0031500, records, 1, 1, 0x61, 0xc0012d00, 6, 2}};
    Resource header{0x20000, std::vector<uint8_t>(304)};
    auto put = [&](size_t offset, auto v) {
        std::memcpy(header.bytes.data() + offset, &v, sizeof(v));
    };
    put(0, 0x34333231u);
    put(4, 0x18u);
    put(8, header.address + 96);
    put(16, Address(pc));
    put(32, header.address + 152);
    put(64, 304u);
    put(68, 240u);
    header.bytes[92] = 2;
    put(152, std::array<Word,4>{0x20c, pc >> 8, 0x20d, 0});
    Resource kernel{pc, std::vector<uint8_t>(240)};
    std::memcpy(kernel.bytes.data(), fill, sizeof(fill));
    capture.resources = {header, kernel};
    return FillBatch(capture);
}

auto rectangle(Pixel color) {
    struct Record {
        float x, y, u, v;
        Pixel color;
    };
    const Record tl{0,0,0,0,color}, tr{width,0,width,0,color};
    const Record bl{0,height,0,height,color}, br{width,height,width,height,color};
    return std::bit_cast<std::array<uint8_t, 120>>(std::array{tl,tr,bl,tr,br,bl});
}
}

int main() try {
    BatchRenderer renderer;
    auto fills = clear(prior);
    auto vertices = rectangle({255,255,255,255});
    const RasterState full{0,0,width,height, 0,0,width,height, BlendMode::disabled, 6};
    std::vector<uint8_t> src((pitch+16)*height, 0xfe), middle(pitch*height, 0x77), out;
    for (Word y = 0; y < height; ++y)
        for (Word x = 0; x < width; ++x)
            std::ranges::copy(x < width/2 ? cyan : red, src.begin() + (pitch+16)*y + x*4);
    BatchImage images[]{{1,width,height,pitch+16,src}, {2,width,height,pitch,middle},
                        {3,width,height,pitch,{},clear_address}};
    BatchDraw draws[]{
        {1,2,vertex,modulation,vertices,full,PrimitiveRoute::modulation_param1,
         {width,height},{width,height},{0.125f,0,0}},
        {2,3,vertex,mask,vertices,full,PrimitiveRoute::interpolated,{width,height},{width,height}}
    };
    auto& first = draws[0];
    auto& last = draws[1];
    last.raster.blend = BlendMode::max_alpha;
    auto render = [&](unsigned programs, unsigned pipelines) {
        if (int rc = renderer.run(images, draws, 3, out, &fills)) return rc;
        check(renderer.translations() == programs && renderer.pipelines() == pipelines &&
              renderer.allocations() == 3, "unexpected batch cache miss or hit");
        check(out.size() == pitch*height, "invalid readback extent");
        return 0;
    };
    auto split = [&](Word boundary, Pixel left, Pixel right) {
        for (Word y = 0; y < height; ++y)
            for (Word x = 0; x < width; ++x) {
                const auto& color = x < boundary ? left : right;
                check(std::equal(color.begin(), color.end(), out.begin() + pitch*y + 4*x),
                      "incorrect batch result");
            }
    };
    constexpr Pixel blended{120,40,80,128};
    if (int rc = render(2,2)) return rc;
    split(32, prior, blended);
    const auto cold = renderer.completion_us();
    first.modulation[2] = std::numbers::pi_v<float>/2;
    if (int rc = render(2,2)) return rc;
    split(24, prior, blended);
    std::cout << "cold_us=" << cold << " warm_us=" << renderer.completion_us() << '\n';

    // Two independent passes write disjoint regions of the same cleared
    // target. The third samples it into a different texture. Neither the
    // second load nor the transition to shader read may lose earlier writes.
    auto patch = first;
    patch.target = 3;
    patch.modulation[2] = 0;
    patch.raster.scissor_width = 12;
    patch.raster.scissor_height = 4;
    auto copy = patch;
    copy.source = 3;
    copy.target = 2;
    copy.raster = full;
    std::array passes{patch, patch, copy};
    for (Word shift : {0u, 6u}) {
        // Move both rectangles and change the clear on the warm run.
        // Pixels vacated by either pass must show the new clear.
        const Pixel background = shift ? Pixel{11,22,33,44} : prior;
        const auto initial = clear(background);
        passes[0].raster.left = 4 + shift;
        passes[0].raster.top = 1;
        passes[1].raster.left = 46 - shift;
        passes[1].raster.top = 3;
        if (int rc = renderer.run(images, passes, 2, out, &initial)) return rc;
        check(renderer.translations() == 2 && renderer.pipelines() == 2 &&
              renderer.allocations() == 3, "scissor change rebuilt batch resources");
        check(out.size() == pitch*height, "invalid sampled target extent");
        for (Word y = 0; y < height; ++y)
            for (Word x = 0; x < width; ++x) {
                const bool left = x >= 4 + shift && x < 16 + shift && y >= 1 && y < 5;
                const bool right = x >= 46 - shift && x < 58 - shift && y >= 3 && y < 7;
                const auto expected = left ? cyan : right ? red : background;
                check(std::equal(expected.begin(), expected.end(), out.begin() + pitch*y + 4*x),
                      "lost prior pass or untouched clear during target transition");
            }
    }

    first.modulation[2] = -std::numbers::pi_v<float>/2;
    last.raster.blend = BlendMode::source_over;
    if (int rc = render(2,3)) return rc;
    split(40, prior, {120,40,80,178});
    first.route = PrimitiveRoute::modulation_param0;
    last.raster.blend = BlendMode::disabled;
    if (int rc = render(3,5)) return rc;
    split(0, prior, red);
    // Reuse the original route, replace the fill and mask only part of
    // the target. Previously rendered contents must never leak across runs.
    first.route = PrimitiveRoute::modulation_param1;
    last.raster.scissor_width = 32;
    first.modulation[2] = std::numbers::pi_v<float>/2;
    fills = clear({5,6,7,8});
    if (int rc = render(3,5)) return rc;
    for (Word x : {0u, 24u, 32u, 63u}) {
        const auto expected = x == 24 ? red : Pixel{5,6,7,8};
        check(std::equal(expected.begin(), expected.end(), out.begin() + 4*x), "stale fill");
    }

    // Change only the active range. No guest vertex offset is applied
    // to the packed records a second time, even on a cached pipeline.
    std::array<uint8_t, 480> stream{};
    for (unsigned i = 0; i < 4; ++i)
        std::ranges::copy(vertices, stream.begin() + i*vertices.size());
    const auto six = out;
    last.raster.vertex_count = 24;
    last.vertices = stream;
    if (int rc = render(3,5)) return rc;
    check(out == six, "changed streamed output");
    last.raster.first_vertex = 24;
    last.raster.vertex_count = 12;
    last.vertices = std::span(stream).last(240);
    if (int rc = render(3,5)) return rc;
    check(out == six, "changed tail output");

    const auto before = out;
    auto reject = [&](auto change) {
        auto input = std::to_array(images);
        auto work = std::to_array(draws);
        auto initial = fills;
        change(input, work, initial);
        try {
            renderer.run(input, work, 3, out, &initial);
        } catch (const Error&) {
            check(out == before && renderer.translations() == 3 && renderer.pipelines() == 5,
                  "invalid batch changed output or cache");
            return;
        }
        throw std::runtime_error("accepted invalid batch");
    };
    reject([](auto& i, auto&, auto&) { i[1].id = 1; });
    reject([](auto& i, auto&, auto&) { i[0].bytes = i[0].bytes.first(100); });
    reject([](auto& i, auto&, auto&) { i[2].fill += 16; });
    reject([](auto& i, auto&, auto&) { i[2].height = 32; });
    reject([](auto&, auto&, auto& f) { f = clear(prior, false); });
    reject([](auto&, auto& d, auto&) { d[1].source = d[1].target; });
    reject([](auto&, auto& d, auto&) { d[1].fragment = modulation; });
    reject([](auto&, auto& d, auto&) { d[0].fragment = mask; });
    reject([](auto&, auto& d, auto&) { d[1].vertex = d[1].vertex.first(112); });
    reject([](auto&, auto& d, auto&) { d[1].vertices = d[1].vertices.first(119); });
    reject([](auto&, auto& d, auto&) { d[0].modulation[0] = 0; });
    reject([](auto&, auto& d, auto&) { d[0].modulation[1] = std::numeric_limits<float>::infinity(); });
    reject([](auto&, auto& d, auto&) { d[1].texture_dimensions[0] = 0; });
    reject([](auto&, auto& d, auto&) { d[1].viewport[0] = 0; });
    // A different RGB compare requires a new translation, even with the
    // same route and bindings. Revisit the original after mutating the
    // host words in place. This time initialize every texture from rows.
    auto changed = std::to_array(mask);
    changed[12] = 0x068692f2;
    last.fragment = changed;
    last.raster = full;
    last.vertices = vertices;
    images[2] = {3,width,height,pitch,middle};
    if (int rc = renderer.run(images, draws, 3, out)) return rc;
    split(24, cyan, red);
    check(renderer.translations() == 4 && renderer.pipelines() == 6, "mask shader key");
    changed[12] = mask[12];
    if (int rc = renderer.run(images, draws, 3, out)) return rc;
    split(24, {119,119,119,119}, red);
    check(renderer.translations() == 4 && renderer.pipelines() == 6, "lost cached mask");
} catch (const Error& e) {
    std::cerr << e.reason << " at offset " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
