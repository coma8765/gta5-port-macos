#include "gpu/metal/batch_renderer.hpp"
#include "observed_fixture.hpp"
#include "gpu/metal/parallel.hpp"

#include <algorithm>
#include <bit>
#include <future>
#include <iostream>
#include <string_view>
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

// Make the first job fail only after a later failure has already been
// captured. There is no timing assumption about Metal driver compilation.
void reversed_errors() {
    std::promise<void> later;
    auto done = later.get_future();
    try {
        metal::parallel_jobs(3, [&](size_t i) {
            if (i == 0) {
                check(done.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
                      "second worker never ran");
                throw Error{"first", 37};
            }
            if (i == 1) throw Error{"second", 0};
            later.set_value();
        });
    } catch (const Error& e) {
        check(e.offset == 37 && std::string_view(e.reason) == "first", "unordered errors");
        return;
    }
    throw std::runtime_error("lost worker exception");
}

int distinct_misses() {
    BatchRenderer renderer;
    constexpr Word w = 64, h = 8;
    const auto vertices = rectangle(w,h);
    const RasterState full{0,0,w,h, 0,0,w,h, BlendMode::disabled,6};
    BatchDraw base{1,3,batch_shaders::vertex,batch_shaders::modulation,vertices,full,
                   PrimitiveRoute::modulation_param1,{w,h},{w,h},{0.125f,0,0}};
    BatchDraw overlay{2,3,batch_shaders::vertex,batch_shaders::mask,vertices,full,
                      PrimitiveRoute::interpolated,{w,h},{w,h}};
    overlay.raster.left = overlay.raster.scissor_width = w/2;
    auto blended = overlay;
    blended.raster.blend = BlendMode::max_alpha;
    // Two program pairs, three pipelines. Each pair has a duplicate draw.
    const std::array draws{base, base, overlay, blended, overlay};
    std::vector<uint8_t> red, green, initial(w*h*4), out{0xcd};
    for (unsigned i = 0; i < w*h; ++i) {
        red.insert(red.end(), {255,0,0,255});
        green.insert(green.end(), {0,255,0,255});
    }
    const BatchImage images[]{{1,w,h,4*w,red},{2,w,h,4*w,green},{3,w,h,4*w,initial}};
    auto reject = [&] {
        auto invalid = draws;
        auto early = std::to_array(batch_shaders::modulation);
        auto late = early;
        early.back() ^= 1;
        late.front() = 0; // Sorts before the earlier failing key.
        invalid[1].fragment = early;
        invalid[2] = invalid[1]; // Report the first request for this program.
        invalid[3] = base;
        invalid[3].fragment = late;
        invalid[4] = base;
        invalid[4].route = PrimitiveRoute::modulation_param0; // valid miss
        const auto before = renderer.stats();
        const auto prior = out;
        try {
            renderer.run(images, invalid, 3, out);
        } catch (const Error& e) {
            check(e.draw_index == 1 && e.offset == 39 && e.operation == early.back() &&
                  e.stage && std::string_view(e.stage) == "fragment" &&
                  std::string_view(e.reason) == "missing_modulation_end", "wrong shader failure");
            const auto after = renderer.stats();
            check(out == prior && before.translations == after.translations &&
                  before.render_pipelines == after.render_pipelines &&
                  before.shader_hits == after.shader_hits && before.render_hits == after.render_hits &&
                  before.textures == after.textures && before.texture_hits == after.texture_hits,
                  "failed translation mutated cache or output");
            return;
        }
        throw std::runtime_error("invalid program accepted");
    };
    for (unsigned pass = 0; pass < 2; ++pass) {
        reject();
        if (int rc = renderer.run(images, draws, 3, out)) return rc;
        check(out.size() == initial.size(), "ordered output size");
        for (Word y = 0; y < h; ++y)
            for (Word x = 0; x < w; ++x) {
                const auto& expected = x < w/2 ? red : green;
                check(std::equal(expected.begin(), expected.begin()+4, out.begin()+4*(y*w+x)),
                      "parallel preparation changed draw order");
            }
        const auto stats = renderer.stats();
        check(stats.translations == 2 && stats.render_pipelines == 3 &&
              stats.shader_hits == pass*2 && stats.render_hits == 2 + pass*5,
              "duplicate shader or blend pipeline compilation");
    }
    return 0;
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
    reversed_errors();
    if (int rc = distinct_misses()) return rc;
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
