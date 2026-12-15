#include "gpu/metal/batch_renderer.hpp"
#include "alpha_fixture.hpp"
#include "batch_shaders.hpp"

#include <algorithm>
#include <bit>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
constexpr Word width = 16, height = 8, pitch = 4 * width;
using Pixel = std::array<uint8_t,4>;

// Generated from tests/gpu/interpolation.s. All four sampled components
// are multiplied by their corresponding vertex color components.
constexpr Word plain[]{
    0xbfa00001, 0xbefc030c, 0xbeea047e, 0xbefe0a7e,
    0xc8200400, 0xc8240500, 0xc8300200, 0xc8280000, 0xc8250501, 0xc8210401,
    0xf0800f08, 0x00400408, 0xc82c0100, 0xc8000300, 0xc8290001, 0xc8310201,
    0xc82d0101, 0xc8010301, 0xbf8c3f70, 0x1008090a, 0x100a1705, 0x100c1906,
    0x100e0f00, 0x5e120f06, 0x5e100b04, 0xbefe046a, 0xf8001c0f, 0x00000908, 0xbf810000
};

void check(bool pass, const char* reason) {
    if (!pass) throw std::runtime_error(reason);
}

auto quad(float left = 0, float right = width, Pixel rgba = {255,255,255,255}) {
    struct Record { float x,y,u,v; Pixel color; };
    const Record tl{0,0,left,0,rgba}, tr{width,0,right,0,rgba};
    const Record bl{0,height,left,height,rgba}, br{width,height,right,height,rgba};
    return std::bit_cast<std::array<uint8_t,120>>(std::array{tl,tr,bl,tr,br,bl});
}

using Rows = std::array<uint8_t,pitch*height>;
void pattern(Rows& rows, Word seed) {
    for (Word i = 0; i < width * height; ++i) {
        const Pixel pixel{0,255,255,uint8_t(seed + i)};
        std::ranges::copy(pixel, rows.begin()+4*i);
    }
}
}

int main() try {
    BatchRenderer renderer;
    Rows a{}, b{}, c{}, blank{};
    pattern(a, 3);
    pattern(b, 56);
    pattern(c, 119);
    const BatchImage images[]{{1,width,height,pitch,a}, {2,width,height,pitch,b},
        {3,width,height,pitch,c}, {4,width,height,pitch,blank}, {5,width,height,pitch,blank}};
    auto uv = quad();
    const auto white = quad();
    const RasterState full{0,0,width,height,0,0,width,height,BlendMode::disabled,6};
    BatchDraw draws[]{
        {1,4,batch_shaders::vertex,batch_shaders::alpha_composite,uv,full,
         PrimitiveRoute::modulation_param1,{width,height},{width,height}},
        {4,5,batch_shaders::vertex,plain,white,full,
         PrimitiveRoute::interpolated,{width,height},{width,height}}
    };
    auto& composite = draws[0];
    composite.profile = BatchFragment::alpha_composite;
    composite.extra_sources = {2,3};
    draws[1].profile = BatchFragment::interpolated;
    std::vector<uint8_t> out;
    auto render = [&](Word green, Word blue, Word alpha, auto column) {
        if (int rc = renderer.run(images, draws, 5, out)) return rc;
        check(renderer.translations() == 2 && renderer.pipelines() == 2 &&
              renderer.allocations() == 5, "resource change rebuilt shaders or textures");
        check(out.size() == blank.size(), "wrong output extent");
        for (Word y = 0; y < height; ++y) {
            for (Word x = 0; x < width; ++x) {
                const auto i = y*width + column(x);
                const Pixel expected{255,uint8_t(green+i),uint8_t(blue+i),uint8_t(alpha+i)};
                check(std::equal(expected.begin(), expected.end(), out.begin()+pitch*y+4*x),
                      "wrong texture slot, UV or export order");
            }
        }
        return 0;
    };
    auto identity = [](Word x){ return x; };
    if (int rc = render(56,3,119,identity)) return rc;
    composite.source = 3;
    composite.extra_sources = {1,2};
    uv = quad(width,0);
    if (int rc = render(3,119,56,[](Word x){ return width-1-x; })) return rc;
    // Replace a texture in place and sample it twice, clamped at the edge.
    pattern(a, 87);
    composite.extra_sources = {1,1};
    uv = quad(-16 * float(width),-float(width));
    if (int rc = render(87,119,87,[](Word){ return 0; })) return rc;

    // Cyan is the masked stage's discard key. Plain interpolation must
    // instead preserve the sampled alpha and multiply the color.
    auto tinted = quad(0,width,{255,64,128,255});
    auto single = draws[1];
    single.source = 1;
    single.vertices = tinted;
    if (int rc = renderer.run(images, std::span(&single,1), 5, out)) return rc;
    for (Word i = 0; i < width * height; ++i) {
        const Pixel expected{0,64,128,uint8_t(87+i)};
        check(std::equal(expected.begin(),expected.end(),out.begin()+4*i), "plain interpolation mismatch");
    }

    const auto before = out;
    auto reject = [&](auto change) {
        auto work = std::to_array(draws);
        auto input = std::to_array(images);
        change(work, input);
        try {
            renderer.run(input, work, 5, out);
        } catch (const Error&) {
            check(out == before && renderer.translations() == 2 && renderer.pipelines() == 2 &&
                  renderer.allocations() == 5, "rejected batch changed output or cache");
            return;
        }
        throw std::runtime_error("invalid fragment batch accepted");
    };
    for (unsigned i : {0u,1u})
        for (Address bad : {0,4,99})
            reject([&](auto& d, auto&){ d[0].extra_sources[i] = bad; });
    reject([](auto&, auto& images){ images[0].id = 20; }); // stale ID still in Metal cache
    reject([](auto&, auto& images){ images[0].bytes = {}; });
    reject([](auto& d, auto&){ d[1].extra_sources[0] = 1; });
    reject([](auto& d, auto&){ d[1].extra_sources[1] = 2; });
    reject([](auto& d, auto&){ d[0].profile.reset(); });
    reject([](auto& d, auto&){ d[1].profile.reset(); });
    reject([](auto& d, auto&){ d[0].route = PrimitiveRoute::modulation_param0; });
    reject([](auto& d, auto&){ d[1].route = PrimitiveRoute::modulation_param1; });
    reject([](auto& d, auto&){ d[1].profile = static_cast<BatchFragment>(99); });
    reject([](auto& d, auto&){ d[0].fragment = d[0].fragment.first(21); });
    auto wrong = std::to_array(batch_shaders::alpha_composite);
    wrong[11] ^= 0x20000;
    reject([&](auto& d, auto&){ d[0].fragment = wrong; });
    auto rebound = std::to_array(plain);
    rebound[11] += 2u << 21;
    reject([&](auto& d, auto&){ d[1].fragment = rebound; });
    for (float bad : {16.5f*width, std::numeric_limits<float>::quiet_NaN()}) {
        auto invalid = quad(0,bad);
        for (unsigned i : {0u,1u}) reject([&](auto& d, auto&){ d[i].vertices = invalid; });
    }
    return render(87,119,87,[](Word){ return 0; });
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
