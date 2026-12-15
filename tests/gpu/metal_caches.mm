#include "gpu/metal/batch_renderer.hpp"
#include "observed_fixture.hpp"

#include <algorithm>
#include <bit>
#include <iostream>
#include <stdexcept>

using namespace ps5::gpu;

namespace {
using Pixel = std::array<uint8_t, 4>;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

FillBatch clear(Word records, Pixel color) {
    // Preserve the fixture's registered kernel, prefix and first binding.
    // Resize both the V# extent and dispatch, keeping its address fixed.
    auto c = observed_fixture();
    auto& words = c.commands.words;
    constexpr size_t prefix = 8, dispatch = 28;
    words.resize(prefix + dispatch);
    check(words[prefix+13] == 0xc0087600 && words[prefix+14] == 0x240 &&
          words[prefix+23] == 0xc0031500, "unexpected fixture dispatch");
    words[prefix+17] = words[prefix+24] = records;
    std::fill_n(words.begin() + prefix + 19, 4, std::bit_cast<Word>(color));
    words.insert(words.end(), {0xc0012d00, 6, 2});
    return FillBatch(c);
}

auto rectangle(float w, float h) {
    struct Vertex {
        float x, y, u, v;
        Pixel rgba;
    };
    constexpr Pixel white{255, 255, 255, 255};
    const Vertex tl{0,0,0,0,white}, tr{w,0,w,0,white};
    const Vertex bl{0,h,0,h,white}, br{w,h,w,h,white};
    return std::bit_cast<std::array<uint8_t, 120>>(std::array{tl,tr,bl,tr,br,bl});
}

struct CacheCase {
    Address target;
    Word width, height, records;
    uint64_t textures, buffers;
};

// The left half sees only the current upload. The right half sees only
// the current dispatch. Both change even when no resource should change.
int render(BatchRenderer& renderer, CacheCase frame, uint8_t index) {
    const auto [target, w, h, records, textures, buffers] = frame;
    const Pixel background{255, index, 180, 255};
    const auto fills = clear(records, background);
    const auto vertices = rectangle(w,h);
    std::vector<uint8_t> source, out;
    for (Word y = 0; y < h; ++y)
        for (Word x = 0; x < w; ++x)
            source.insert(source.end(), {uint8_t(x), uint8_t(y), index, 255});
    const BatchImage images[]{
        {1, w, h, w*4, source},
        {target, w, h, w*4, {}, fills.extent(0).address}
    };
    const RasterState left{0,0,double(w),double(h), 0,0,w/2,h, BlendMode::disabled,6};
    const BatchDraw draws[]{
        {1, target, batch_shaders::vertex, batch_shaders::modulation, vertices,
         left, PrimitiveRoute::modulation_param1, {float(w),float(h)},
         {int32_t(w),int32_t(h)}, {0.125f,0,0}}
    };
    if (int rc = renderer.run(images, draws, target, out, &fills)) return rc;
    check(out.size() == source.size(), "wrong cached texture extent");
    for (Word y = 0; y < h; ++y)
        for (Word x = 0; x < w; ++x) {
            const Pixel sampled{uint8_t(x), uint8_t(y), index, 255};
            const auto& expected = x < w/2 ? sampled : background;
            check(std::equal(expected.begin(), expected.end(), out.begin() + 4*(y*w+x)),
                  "stale upload or fill");
        }

    const auto stats = renderer.stats();
    const uint64_t frames = index;
    check(stats.textures == textures && stats.texture_hits == 2*frames - textures,
          "texture identity or shape");
    check(stats.buffers == buffers && stats.buffer_hits == frames - buffers,
          "fill buffer address or extent");
    check(stats.translations == 1 && stats.render_pipelines == 1 && stats.compute_pipelines == 1,
          "dynamic input forced a recompilation");
    check(stats.shader_hits == frames-1 && stats.render_hits == frames-1 && stats.compute_hits == frames-1,
          "shader or pipeline reuse");
    check(stats.retained_bytes >= source.size()*2 + records*16, "missing retained storage");
    return 0;
}
}

int main() try {
    constexpr CacheCase frames[]{
        // target, width, height, fill records, cumulative textures and buffers
        {2, 64,16,256, 2,1},
        {2, 64,16,256, 2,1}, // refresh both payloads in place
        {2,128, 8,256, 4,1}, // same byte count, different texture shapes
        {2,128, 8,4096, 4,2}, // larger fill allocation, same image and address
        {2,128,128,4096, 6,2}, // now consume the entire larger buffer
        {3,128,128,4096, 7,2}, // evict target 2, retain source 1
        {2,128,128,4096, 8,2}, // reintroduce target 2 at its old dimensions
        {2,128, 8,256,10,3}, // shrink both textures and the buffer
        {2,128, 8,256,10,3}
    };
    BatchRenderer renderer;
    uint8_t index = 0;
    uint64_t small{}, large{};
    for (auto frame : frames) {
        if (int rc = render(renderer, frame, ++index)) return rc;
        // Metal may pad allocations. Compare identical live shapes instead
        // of assuming a fixed page size when verifying resource eviction.
        const auto retained = renderer.stats().retained_bytes;
        if (index == 3) small = retained;
        if (index == 5) large = retained;
        if (index == 6 || index == 7) check(retained == large, "evicted target still counted");
        if (index >= 8) check(retained == small, "larger storage still counted");
    }
} catch (const Error& e) {
    std::cerr << e.reason << " at offset " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
