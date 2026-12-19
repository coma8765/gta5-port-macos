#include "gpu/tiled.hpp"
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("tiled surface mismatch");
}
static void reject(auto fn, std::string_view reason) {
    try { fn(); }
    catch (const Error& e) { check(reason == e.reason); return; }
    throw std::runtime_error("unexpected tiled surface");
}

int main() {
    constexpr Address base = 0x123400010000;
    std::array<Word, 8> image{Word(base >> 8), 0xc3800012, 0x2cc04f, 0x91b00fac, 0, 0x700000};
    std::array<Word, 4> sampler{0x92, 0xfff000, 0x5000000, 0};
    auto sample = [&]{ return tiled_image(image, sampler); };
    const auto surface = sample();
    check(surface.address == base && surface.width == 320 && surface.height == 180);
    check(surface.size == 6 * 65536);
    const std::array<Word, 4> color{3,3,3,3};
    const BufferExtent fill{base, 16, 24576, 393216};
    surface.check_clear(fill, color);
    reject([&]{ surface.check_clear(fill, {1,1,1,2}); }, "nonuniform_clear");
    for (auto bad : {BufferExtent{base+256,16,24576,393216}, BufferExtent{base,16,24575,393200},
                     BufferExtent{base,16,24577,393232}, BufferExtent{base,32,12288,393216}})
        reject([&]{ surface.check_clear(bad, color); }, "tiled_extent");
    for (Word i : {3,4,5,6,7}) {
        image[i] ^= 1;
        reject(sample, "unsupported_tiled_image");
        image[i] ^= 1;
    }
    image[0]++;
    reject(sample, "tiled_alignment");
    image[0]--;
    image[2] = 31 | (127 << 14);
    check(sample().size == 65536);
    image[2] += 1;
    check(sample().size == 131072);
    sampler[0] = 0;
    reject(sample, "unsupported_sampler");
    sampler[0] = 0x92;
    image = {};
    check(unbound_image(image, sampler));
    for (auto& x : image) {
        x = 1;
        check(!unbound_image(image, sampler));
        x = 0;
    }
    reject([&]{ unbound_image(image, {}); }, "unsupported_sampler");
    reject(sample, "null_image");

    std::array<Word, 16> regs{0x318,Word(base >> 8),0x390,0x12,0x31b,0,0x31c,0x8028,
                              0x31d,0,0x31e,0x48,0x3b0,0x4fc0b3,0x3b8,0x4dc6c000};
    auto target = [&] {
        Snapshot state[]{ {0x1000,{reinterpret_cast<const uint8_t*>(regs.data()),sizeof(regs)}} };
        const Word commands[]{0xc0039f00,0x1000,0,0x80000000,8,0xc0012d00,6,2};
        auto events = CommandReducer{}.reduce_ordered({commands,state},0x8000);
        return tiled_target(std::get<CommandEvent>(events.at(0)));
    };
    std::array<Word,8> half_image{Word(base >> 8), Word(base >> 40) | 0xc4700000u,
        (179u << 14) | 79u, 0x91b00fac, 0, 0x700000u, 0, 0};
    const auto half = tiled_image_geometry(half_image, TiledFormatPolicy::compiled);
    check(half.format == TiledPixelFormat::rgba16_float && half.width == 320 &&
          half.height == 180 && half.size == 589824 && half.row_bytes() == 2560);
    const BufferExtent half_fill{base,16,36864,589824};
    half.check_clear(half_fill, {1,2,1,2});
    reject([&] { half.check_clear(half_fill, {1,2,2,1}); }, "nonuniform_clear");
    reject([&] { (void)tiled_image_geometry(half_image); }, "unsupported_tiled_image");
    half_image[1] = Word(base >> 40) | 0xc1d00000u;
    half_image[3] = 0x91b0022c;
    const auto rg = tiled_image_geometry(half_image, TiledFormatPolicy::compiled);
    check(rg.format == TiledPixelFormat::rg16_float && rg.size == 393216 && rg.row_bytes() == 1280);
    half_image[3] = 0x91b00fac;
    reject([&] { (void)tiled_image_geometry(half_image, TiledFormatPolicy::compiled); }, "unsupported_tiled_image");

    check(target() == surface);
    for (Word i : {5,7,9,11,15}) {
        regs[i] ^= 1;
        reject(target, "unsupported_tiled_target");
        regs[i] ^= 1;
    }
}
