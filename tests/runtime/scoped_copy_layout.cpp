#include "scoped_image_copy.hpp"
#include "scoped_validation.hpp"
#include "scoped_copy_program_test.hpp"
#include "scoped_dcc_copy_test.hpp"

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

void verify_2d_copy() {
    ScopedCopyShader shader{};
    shader.source = red;
    shader.grid = {2, 2, 1};
    auto target = red;
    target[0] += 32 * 256; // adjacent to the 944x944 source
    target[2] = (128u << 14) | 64u; // 260x129
    std::array<uint32_t,12> c{251,120,UINT32_MAX,0,935,935,0,0,9,9,1};
    const auto op = plan_image_copy(shader, c, target);
    check(op.layer == 0 && op.target.slice_pitch == 4 * 65536 &&
          op.target.width == 260 && op.target.height == 129);
    ps5::services::ScopedMap unmapped;
    auto failure = [&](ScopedImageCopy copy, size_t budget, std::string_view reason,
                       std::string_view stage, size_t bytes) {
        try { check_copy_allocation(copy, unmapped, 42, budget); check(false); }
        catch (const ps5::gpu::Error& e) {
            check(reason == e.reason && stage == e.stage && !e.address && e.offset == 42 && e.bytes == bytes);
            std::ostringstream out;
            ScopedValidation{}.report(out, e.reason, 1, 2, &e);
            check(out.str().find(R"("gpu":{"offset":42,"address":0,"bytes":)" +
                                 std::to_string(bytes) + R"(,"stage":")" + e.stage + R"("})") != std::string::npos);
        }
    };
    failure(op, 0, "scoped_copy_batch_budget", "target_slice", op.target.slice_pitch);
    failure(op, op.target.slice_pitch, "scoped_copy_unmapped_range", "target_view", op.target.footprint);
    auto oversized = op;
    oversized.target.slice_pitch = 65*65536;
    failure(oversized, 0, "scoped_copy_plane_limit", "target_slice", 65*65536);
    oversized.source.slice_pitch = 66*65536;
    failure(oversized, 0, "scoped_copy_plane_limit", "source_slice", 66*65536);
    std::vector<uint8_t> source(op.source.slice_pitch), output(op.target.slice_pitch, 0xff);
    source[op.source.offset(943,943) + 1] = 0xab;
    apply_image_copy(op, source, output);
    check(output[op.target.offset(259,128) + 1] == 0xab &&
          std::ranges::count(output, 0xff) == output.size() - 9*9*2);
    for (auto i : {0,1,4,5,8,9}) {
        auto bad = c;
        ++bad[i];
        reject([&] { plan_image_copy(shader, bad, target); });
    }
    for (auto i : {8,9}) {
        auto bad = c;
        bad[i] = 0;
        reject([&] { plan_image_copy(shader, bad, target); });
    }
    auto overlapping = target;
    overlapping[0] -= 256;
    reject([&] { plan_image_copy(shader, c, overlapping); });
    overlapping[0] = red[0] - 256;
    reject([&] { plan_image_copy(shader, c, overlapping); });
    shader.constants = op.target.address - sizeof(c) + 4;
    reject([&] { plan_image_copy(shader, c, target); });
    shader.constants -= 4;
    shader.destination = op.target.address + op.target.slice_pitch - 4;
    reject([&] { plan_image_copy(shader, c, target); });
    shader.destination += 4;
    check(plan_image_copy(shader, c, target).width == 9);
}
}

int main() try {
    verify_copy_program(check, [](auto action) { reject(action); });
    verify_dcc_copy(check, [](auto action) { reject(action); });
    verify_2d_copy();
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
    auto alias = constants;
    alias[2] = 0;
    reject([&] { plan_image_copy(shader, alias, array); });
    alias[2] = 1;
    check(plan_image_copy(shader, alias, array).layer == 1);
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
