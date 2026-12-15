#include "gpu/metal/batch_renderer.hpp"
#include "gpu/shader/color_program.hpp"
#include "batch_shaders.hpp"
#include "color_fixture.hpp"
#include "procedural_fixture.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;
constexpr Word width = 16, height = 8, pitch = width * 4;
using Image = std::array<uint8_t,pitch*height>;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

auto quad(float right = width) {
    struct Record { float x,y,u,v; Word tint; };
    const Record a{0,0,0,0,0}, b{width,0,right,0,0};
    const Record c{0,height,0,height,0}, d{width,height,right,height,0};
    return std::bit_cast<std::array<uint8_t,120>>(std::array{a,b,c,b,d,c});
}

// Synthetic stripes in color.s. Two scissored draws share one program
// but have independent parameters and export disjoint halves of the target.
uint8_t expected(const BatchDraw& d, unsigned x, unsigned y, uint8_t alpha, unsigned lane) {
    if (lane == 3) return 255;
    const auto [sx,sy,phase] = d.modulation;
    const double u = (x+0.5)*sx/width, v = (y+0.5)*sy/height;
    const double offset = (u-phase)/8 - (alpha > 127 ? 0.25 : 0);
    const double ramp = offset - std::floor(offset);
    const double delta = (u > v ? ramp : 1-ramp) - 0.5;
    const double bias = delta < 0 ? 0.25 : 0.125;
    const double factor = (0.75*std::abs(delta) + 0.125 + bias*bias)*2.25;
    const double value = std::clamp(factor * std::min(0.5f,d.color[lane]), 0., 1.);
    if (!value) return 0;
    const int precision = std::min(24,10-std::ilogb(value));
    const double rtz = std::ldexp(std::floor(std::ldexp(value,precision)),-precision);
    return uint8_t(std::nearbyint(255*rtz));
}
}

int main() try {
    const auto vertices = quad();
    Image input{}, blank{};
    for (unsigned i = 0; i < width*height; ++i)
        input[4*i+3] = i%3 ? 127 : 128;
    const BatchImage images[]{{1,width,height,pitch,input},{2,width,height,pitch,blank}};
    const RasterState half{0,0,width,height,0,0,width/2,height,BlendMode::disabled,6};
    BatchDraw first{1,2,batch_shaders::vertex,color_fixture,vertices,half,
                    PrimitiveRoute::modulation_param1,{width,height},{width,height},{2,2,0.125f}};
    first.profile = BatchFragment::color;
    first.color = {0.25f,0.375f,0.75f,1};
    std::array draws{first,first};
    auto& second = draws[1];
    second.raster.left = width/2;
    second.color = {-0.25f,0.5f,0.125f,1};

    BatchRenderer renderer;
    std::vector<uint8_t> out;
    unsigned passes = 0;
    uint64_t retained = 0;
    auto stats = [&] {
        const auto s = renderer.stats();
        check(s.textures == 2 && !s.buffers && s.translations == 1 &&
              s.render_pipelines == 1 && !s.compute_pipelines &&
              s.retained_bytes == retained && retained, "cache growth");
        check(s.shader_hits == passes-1 && s.render_hits == 2*passes-1 &&
              s.texture_hits == 2*(passes-1), "unexpected cache hits");
    };
    auto run = [&] {
        const auto previous = out;
        if (int rc = renderer.run(images,draws,2,out)) return rc;
        if (++passes == 1) retained = renderer.stats().retained_bytes;
        stats();
        check(out.size() == blank.size() && out != previous, "unchanged output or invalid size");
        for (Word y = 0; y < height; ++y)
            for (Word x = 0; x < width; ++x) {
                const auto i = y*pitch+4*x;
                const auto& d = draws[x >= width/2];
                for (unsigned k = 0; k < 4; ++k)
                    check(out[i+k] == expected(d,x,y,input[i+3],k), "incorrect color output");
            }
        return 0;
    };
    if (int rc = run()) return rc;
    second.color = {0.125f,0.25f,0.375f,0};
    if (int rc = run()) return rc;
    second.modulation[2] = -0.25f;
    if (int rc = run()) return rc;
    second.modulation[0] = 4;
    second.modulation[1] = 8;
    if (int rc = run()) return rc;

    auto reject = [&](auto mutation, std::string_view reason, size_t offset, bool graph = false) {
        auto changed = draws;
        mutation(changed[1]);
        const auto previous = out;
        try {
            renderer.run(images,changed,2,out);
        } catch (const Error& e) {
            if (e.reason != reason || e.offset != offset) throw;
            if (graph)
                check(e.draw_index == 1 && e.stage && std::string_view(e.stage) == "fragment",
                      "lost late shader diagnostic");
            check(out == previous, "invalid draw published an image");
            stats();
            return;
        }
        throw std::runtime_error("invalid color draw accepted");
    };
    reject([](auto& d){ d.color[3] = NAN; }, "invalid_color_vector", 9, true);
    reject([](auto& d){ d.modulation[2] = INFINITY; }, "invalid_color_phase", 34, true);
    reject([](auto& d){ d.modulation[1] = 0; }, "invalid_color_scale", 2, true);
    const auto stretched = quad(2*width);
    reject([&](auto& d){ d.vertices = stretched; d.modulation[0] = 0x1p120f; }, "color_range", 22, true);
    reject([](auto& d){ d.route = PrimitiveRoute::modulation_param0; }, "invalid_batch_route", 1);
    reject([](auto& d){ d.profile.reset(); }, "invalid_batch_shader", 1);
    reject([](auto& d){ d.fragment = {}; }, "invalid_batch_shader", 1);
    std::vector<Word> padded(color_fixture.begin(),color_fixture.end());
    padded.push_back(0xbf810000);
    reject([&](auto& d){ d.fragment = padded; }, "color_trailing_code", color_fixture.size(), true);
    padded.resize(max_color_words+1);
    reject([&](auto& d){ d.fragment = padded; }, "invalid_batch_shader", 1);
    reject([](auto& d){ d.extra_sources[0] = 1; }, "unexpected_batch_source", 1);
    reject([](auto& d){ d.fragment = procedural_fixture; }, "invalid_color_pair", 2, true);
    second.modulation = first.modulation;
    return run();
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
