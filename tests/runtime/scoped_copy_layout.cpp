#include "scoped_image_copy.hpp"

#include <array>
#include <iostream>

namespace {
using namespace ps5::runtime::live_profile;
using Image = std::array<uint32_t, 8>;
constexpr Image rgba{0x10000000,0xc4b00000,0x003ac03a,0x90900fac,0,0x700000,0,0};
constexpr Image red{0x20000000,0xc0b00000,0x00ebc0eb,0x90900204,0,0x700000,0,0};

void check(bool ok) {
    if (!ok) throw std::runtime_error("incorrect tiled copy layout");
}

void reject(auto action) {
    try { action(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("invalid tiled copy accepted");
}

// Independent one-bit byte offsets from TextureDetile.comp. Check every
// texel in the partially padded last block as well as complete blocks.
void verify(const Image& image, size_t bytes, uint32_t side, uint32_t format,
            uint32_t pixel, std::span<const uint32_t> xb, std::span<const uint32_t> yb) {
    const auto view = scoped_copy_layout(image);
    check(view.address == uint64_t(image[0]) << 8 && view.width == side && view.height == side &&
          view.layers == 1 && view.footprint == bytes && view.slice_pitch == bytes &&
          view.pixel_bytes == pixel && view.format == format);
    auto contribution = [](uint32_t value, std::span<const uint32_t> bits) {
        uint32_t offset = 0;
        for (size_t i = 0; i < bits.size(); ++i)
            if (value & (1u << i)) offset += bits[i];
        return offset;
    };
    for (uint32_t y = 0; y < side; ++y) {
        for (uint32_t x = 0; x < side; ++x) {
            const size_t block = 4 * (y >> yb.size()) + (x >> xb.size());
            const auto offset = view.offset(x,y);
            check(offset == block * 65536 + contribution(x,xb) + contribution(y,yb));
            check(offset + pixel <= view.footprint);
        }
    }
    reject([&] { view.offset(side,0); });
    reject([&] { view.offset(0,side); });
    reject([&] { view.offset(0,0,1); });
}
}

int main() try {
    verify(rgba, 16 * 65536, 236, 75, 16, std::array{64u,128u,512u,2048u,8192u,32768u},
           std::array{16u,32u,256u,1024u,4096u,16384u});
    verify(red, 32 * 65536, 944, 11, 2, std::array{2u,4u,8u,128u,512u,2048u,8192u,32768u},
           std::array{16u,32u,64u,256u,1024u,4096u,16384u});

    auto array = rgba;
    array[3] = 0xd0900fac;
    array[4] = 2;
    const auto whole = scoped_copy_layout(array);
    check(whole.layers == 3 && whole.footprint == 3 * 1048576 &&
          whole.offset(64,64,2) == 2 * 1048576 + 5 * 65536);
    reject([&] { whole.offset(0,0,3); });
    ScopedCopyShader shader{};
    shader.array = true;
    shader.grid = {2, 1, 1};
    shader.source = rgba;
    std::array<uint32_t,12> constants{61,63,2,0,120,127,0,0,9,5,1,0x12345678};
    auto op = plan_image_copy(shader, constants, array);
    std::vector<uint8_t> src(whole.slice_pitch, 0x5a), dst(whole.slice_pitch, 0xdd);
    src[whole.offset(128,131)] = 0x87;
    apply_image_copy(op, src, dst);
    check(dst[whole.offset(69,67)] == 0x87 && dst[whole.offset(61,63)] == 0x5a &&
          std::ranges::count(dst,0xdd) == dst.size() - 9*5*16);
    reject([&] { apply_image_copy(op, src, std::span(dst).first(8)); });
    for (auto i : {0,1,2,4,5,8,9,10}) {
        auto bad = constants;
        bad[i] = UINT32_MAX;
        reject([&] { plan_image_copy(shader, bad, array); });
    }
    shader.grid[0]++;
    reject([&] { plan_image_copy(shader, constants, array); });
    array[4] |= 1u << 16;
    const auto sub = scoped_copy_layout(array);
    check(sub.layers == 2 && sub.address == whole.address + whole.slice_pitch &&
          sub.address + sub.offset(235,235,1) == whole.address + whole.offset(235,235,2));
    array[4] = 3u << 16 | 2;
    reject([&] { scoped_copy_layout(array); });
    reject([&] { scoped_copy_layout(std::span(rgba).first(7)); });
    for (const auto [index,mask] : std::array<std::array<unsigned,2>,12>{{
             {0,1}, {0,rgba[0]}, {1,1u<<20}, {1,1u<<8}, {2,1u<<12},
             {3,1}, {3,1u<<16}, {3,1u<<20}, {4,1}, {5,16}, {6,1}, {7,1}}}) {
        auto bad = rgba;
        bad[index] ^= mask;
        reject([&] { scoped_copy_layout(bad); });
    }
    auto overflow = rgba;
    overflow[0] = 0xffffff00;
    overflow[1] |= 255;
    reject([&] { scoped_copy_layout(overflow); });
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
