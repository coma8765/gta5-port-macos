#include "gpu/metal/batch_renderer.hpp"
#include "gpu/shader/procedural.hpp"
#include "batch_shaders.hpp"
#include "filter_fixture.hpp"
#include "procedural_fixture.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iostream>
#include <stdexcept>

using namespace ps5::gpu;
namespace {
constexpr int width = 32, height = 16;
using Rows = std::array<uint8_t,4 * width * height>;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

auto quad(float last_v = height) {
    struct Record { float x,y,u,v; Word color = 0; };
    const Record tl{0,0,0,0}, tr{width,0,width,0}, bl{0,height,0,height}, br{width,height,width,height};
    auto records = std::array{tl,tr,bl,tr,br,bl};
    records.back().v = last_v;
    return std::bit_cast<std::array<uint8_t,120>>(records);
}

// An isolated white impulse makes the seven weights directly observable.
void verify_filter(const std::vector<uint8_t>& pixels, int step, bool vertical) {
    constexpr int taps[2][4]{{22,12,6,3},{26,11,6,2}}; // in units of 1/64
    Rows expected{};
    for (int tap = -3; tap <= 3; ++tap) {
        const int x = width/2 + (vertical ? 0 : tap*step);
        const int y = height/2 + (vertical ? tap*step : 0);
        const auto level = std::lround(255.0*taps[vertical][std::abs(tap)]/64);
        std::fill_n(expected.begin()+4*(y*width+x),4,level);
    }
    check(std::ranges::equal(pixels,expected), "wrong filter axis, weight or spacing");
}

// Geometric oracle for procedural.s. The unequal side lengths avoid
// equality in the branch and the UVs have no nearest-sample ties.
void verify_procedural(const std::vector<uint8_t>& pixels, std::array<float,3> params) {
    auto [dx,dy,phase] = params;
    check(pixels.size() == sizeof(Rows), "wrong extent");
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            double u = (x+.5)/width, v = (y+.5)/height;
            double t = 2*u + phase/2;
            double column = (t-std::floor(t))/dx + (u > v ? u/8 : 0);
            double steps = (v > .5 ? 3 : 1) - (u > .5 ? 1 : 0);
            double row = (1+v)/8 + std::abs(v-.5)/dy + steps/16;
            int i = 4*(y*width+x);
            check(pixels[i] == int(column*16) && pixels[i+1] == int(row*16) &&
                  pixels[i+2] == 0 && pixels[i+3] == 255, "wrong procedural coordinates or export");
        }
    }
}
}

int main() try {
    Rows impulse{}, blank{};
    std::fill_n(impulse.begin()+4*(width*height/2+width/2),4,255);
    std::array<uint8_t,16*16*4> grid{};
    for (int i = 0; i < 256; ++i) {
        grid[i*4] = i%16;
        grid[i*4+1] = i/16;
    }
    BatchImage images[]{{1,width,height,width*4,impulse},{2,width,height,width*4,blank},
                        {3,16,16,64,grid}};
    const auto records = quad();
    const RasterState full{0,0,width,height,0,0,width,height,BlendMode::disabled,6};
    BatchDraw h{1,2,batch_shaders::vertex,batch_shaders::horizontal_filter,records,full,
                PrimitiveRoute::modulation_param1,{width,height},{width,height}};
    h.profile = BatchFragment::horizontal_filter;
    h.filter_step = 1;
    auto v = h;
    v.fragment = batch_shaders::vertical_filter;
    v.profile = BatchFragment::vertical_filter;
    // Reach the registered profile length using v_max_f32 v20,v20,v20
    // on the live U coordinate immediately before IMAGE_SAMPLE.
    std::vector<Word> program(procedural_fixture.begin(),procedural_fixture.end());
    program.insert(program.begin()+49,procedural_words-program.size(),0x20282914);
    auto p = h;
    p.source = 3;
    p.profile = BatchFragment::procedural;
    p.fragment = program;
    p.modulation = {2,4,.125f};

    BatchRenderer renderer;
    std::vector<uint8_t> out{17};
    auto reject = [&](BatchDraw draw, auto change, std::string_view reason) {
        BatchDraw pair[]{draw,draw};
        change(pair[1]);
        auto before = out;
        auto count = renderer.translations(), pipelines = renderer.pipelines();
        try {
            renderer.run(images,pair,2,out);
        } catch (const Error& e) {
            if (reason != e.reason) throw;
            if (reason.starts_with("invalid_procedural") || reason == "procedural_range")
                check(e.draw_index == 1, "wrong procedural draw");
            check(out == before && renderer.translations() == count && renderer.pipelines() == pipelines,
                  "rejected batch changed cache or output");
            return;
        }
        throw std::runtime_error("accepted invalid input");
    };
    for (int step : {1,2,1}) {
        reject(p,[](auto& d){ d.modulation[1] = 0; },"invalid_procedural_divisor");
        reject(p,[](auto& d){ d.modulation[2] = INFINITY; },"invalid_procedural_phase");
        reject(p,[](auto& d){ d.modulation[0] = 0x1p-121f; },"procedural_range");
        const auto large = quad(-16*height);
        reject(p,[&](auto& d){ d.vertices = large; d.modulation[1] = 0x1p-117f; },"procedural_range");
        for (auto draw : {h,v,p}) {
            reject(draw,[](auto& d){ d.route = PrimitiveRoute::modulation_param0; },"invalid_batch_route");
            reject(draw,[](auto& d){ d.profile.reset(); },"invalid_batch_shader");
            reject(draw,[](auto& d){ d.fragment = d.fragment.subspan(1); },
                   draw.profile == BatchFragment::procedural ? "unsupported_prefetch" : "invalid_batch_shader");
            if (draw.profile == BatchFragment::procedural) continue;
            reject(draw,[](auto& d){ d.filter_step = NAN; },"invalid_filter_spacing");
            reject(draw,[](auto& d){ d.filter_step = 0x1p100f; },"invalid_filter_spacing");
            draw.filter_step = float(step);
            if (int rc = renderer.run(images,{&draw,1},2,out)) return rc;
            verify_filter(out,step,draw.profile == BatchFragment::vertical_filter);
        }
        p.modulation = step == 1 ? std::array{2.f,4.f,.125f} : std::array{4.f,2.f,-.125f};
        if (int rc = renderer.run(images,{&p,1},2,out)) return rc;
        verify_procedural(out,p.modulation);
        check(renderer.translations() == 3 && renderer.pipelines() == 3, "rebuilt on constant change");
    }
    // The registered decoder can also select shorter arithmetic graphs.
    p.fragment = procedural_fixture;
    if (int rc = renderer.run(images,{&p,1},2,out)) return rc;
    verify_procedural(out,p.modulation);
    check(renderer.translations() == 4 && renderer.pipelines() == 4, "procedural code cache collision");
    std::vector<Word> trailing(procedural_fixture.begin(),procedural_fixture.end());
    trailing.push_back(0xbf810000);
    reject(p,[&](auto& d){ d.fragment = trailing; },"procedural_trailing_code");
    trailing.resize(max_procedural_words+1);
    reject(p,[&](auto& d){ d.fragment = trailing; },"invalid_batch_shader");
    reject(v,[](auto& d){ d.fragment = batch_shaders::horizontal_filter; },"invalid_batch_shader");
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
