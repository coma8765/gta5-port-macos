#include "gpu/tiled.hpp"
#include "gpu/guest_surface_write.hpp"
#include <limits>
#include <map>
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

static void packed_color() {
    check(pack_rgb10a2({1.f, 0.f, 0.f, 0.f}) == 0x3ff);
    check(pack_rgb10a2({0.f, 1.f, 0.f, 0.f}) == 0xffc00);
    check(pack_rgb10a2({-1.f, 0.f, 2.f, 0.5f}) == 0xbff00000);
    check(unpack_rgb10a2(0xc00ffc00) == std::array<float,4>{0,1,0,1});
    reject([] { (void)pack_rgb10a2({0,0,std::numeric_limits<float>::quiet_NaN(),0}); },
           "invalid_packed_color");
    for (Word i = 0; i <= 1023; ++i) {
        const Word pixel = i | ((1023-i) << 10) | (i << 20) | ((i & 3) << 30);
        check(pack_rgb10a2(unpack_rgb10a2(pixel)) == pixel);
    }

    constexpr Address base = 0x123400010000;
    std::array<Word,8> image{Word(base >> 8), 0x03200012, 32, 0x91b00fac,
                             0, 0x700000, 0x806b0000, 0x12000};
    const auto surface = packed_dcc_image_geometry(image);
    check(surface == color_tiles(base, 129, 1, TiledPixelFormat::rgb10a2_unorm));
    check(surface != rgba_tiles(base, 129, 1) && surface.size == 131072 && surface.row_bytes() == 516);
    reject([&] { (void)tiled_image_geometry(image, TiledFormatPolicy::compiled); }, "unsupported_tiled_image");
    for (auto i : {3, 4, 5, 6}) {
        auto bad = image;
        bad[i] ^= 1;
        reject([&] { (void)packed_dcc_image_geometry(bad); }, "unsupported_packed_dcc_image");
    }
    auto bad = image;
    bad[1] ^= 1u << 20; // SNORM
    reject([&] { (void)packed_dcc_image_geometry(bad); }, "unsupported_packed_dcc_image");
    bad = image;
    bad[6] &= 0xffffff;
    bad[7] = 0;
    reject([&] { (void)packed_dcc_image_geometry(bad); }, "unsupported_packed_dcc_image");

    std::map<Word,Word> cx{{0x327, Word(base >> 8)}, {0x391, 0x12}, {0x32a, 0}, {0x32b, 0x10008024},
                           {0x32c, 0}, {0x32d, 0x180028}, {0x3b1, 128 << 14}, {0x3b9, 0x4dc6c000}};
    auto get = [&](Word reg) -> std::optional<Word> {
        if (auto it = cx.find(reg); it != cx.end()) return it->second;
        return {};
    };
    check(packed_dcc_target_from_cx(get, 1) == surface);
    reject([&] { (void)packed_dcc_target_from_cx(get); }, "missing_packed_dcc_register");
    reject([&] { (void)packed_dcc_target_from_cx(get, 8); }, "unsupported_packed_dcc_target");
    for (Word mask : {0x4u, 0x100u, 0x800u, 0x2000u, 0x10000000u}) {
        cx[0x32b] ^= mask;
        reject([&] { (void)packed_dcc_target_from_cx(get, 1); }, "unsupported_packed_dcc_target");
        cx[0x32b] ^= mask;
    }
    // First texel in each 64 KiB tile, with guest padding left intact.
    std::vector<uint8_t> guest(surface.size, 0xa5), linear(surface.row_bytes());
    linear[0] = 0xff;
    linear[1] = 0x03;
    linear.back() = 0xc0;
    write_guest_surface(surface, linear, guest);
    check(guest_surface_offset(surface, 128, 0) == 65536 && guest[0] == 255 &&
          guest[1] == 3 && guest[65539] == 0xc0 && guest[65540] == 0xa5);
}

static void cross_tile_offsets() {
    constexpr Address base = 0x10000;
    constexpr size_t tile = 65536;
    const auto half = color_tiles(base,129,129,TiledPixelFormat::rgba16_float);
    // Bit 11 is X5 XOR Y6. The second row flips the pipe, the third resets it.
    check(guest_surface_offset(half,0,64) == 2*tile + 2048);
    check(guest_surface_offset(half,32,64) == 2*tile);
    check(guest_surface_offset(half,128,64) == 3*tile + 2048);
    check(guest_surface_offset(half,0,128) == 4*tile);
    const auto rgba = rgba_tiles(base,129,129);
    check(guest_surface_offset(rgba,0,64) == 16384+2048);
    check(guest_surface_offset(rgba,128,128) == 3*tile);
}

int main() {
    cross_tile_offsets();
    packed_color();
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
