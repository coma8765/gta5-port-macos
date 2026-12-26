#include "gpu/indexed_depth.hpp"
#include "gpu/indexed_z16.hpp"
#include <bit>
#include <stdexcept>
#ifdef CHECK_ANYPS5
#include "TextureSwizzleEquations.hpp"
#endif

namespace {
using namespace ps5::gpu;
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed depth check failed");
}
void reject(auto f) {
    try { f(); } catch (const Error&) { return; }
    throw std::runtime_error("accepted unsupported depth state");
}

// Compare the complete tile permutation, optionally against the pinned
// Graphics/include directory (-DCHECK_ANYPS5 -I.../Graphics/include).
void offsets(Word b) {
    Word w = b == 4 ? 128 : 256, h = b == 1 ? 256 : 128;
    std::vector<bool> seen(65536 / b);
#ifdef CHECK_ANYPS5
    auto eq = AgcDriver::Graphics::FindTextureSwizzleEquation(24, b);
    check(eq);
#endif
    for (Word y = 0; y < h; ++y) for (Word x = 0; x < w; ++x) {
        const auto pos = indexed_depth_offset(w, b, x, y);
        check(pos < 65536 && pos % b == 0 && !seen[pos / b]);
        seen[pos / b] = true;
#ifdef CHECK_ANYPS5
        Word reference = 0;
        for (Word bit = 0; bit < 16; ++bit)
            reference |= (std::popcount(eq->bits[bit] & (x | y << 12)) & 1u) << bit;
        check(pos == reference);
#endif
        check(indexed_depth_offset(w + 1, b, x + w, y + h) == pos + 3 * 65536);
    }
}

void sampled_z16() {
    constexpr Address base = 0x123456780000;
    auto image = [](Address a, Word w, Word h) {
        return std::array<Word,8>{Word(a>>8),Word(a>>40) | (7u<<20) | ((w-1)<<30),
            ((w-1)>>2) | ((h-1)<<14),0xd1800204,0,0x700000,0,0};
    };
    const auto d = image(base,240,135);
    const auto view = indexed_z16(d);
    check(view.address == base && view.width == 240 && view.height == 135 && view.bytes == 131072);
    std::vector<uint8_t> raw(view.bytes,0xa5);
    for (Word y=0; y<view.height; ++y)
        for (Word x=0; x<view.width; ++x) {
            auto pos = indexed_depth_offset(view.width,2,x,y);
            raw[pos] = uint8_t(x);
            raw[pos+1] = uint8_t(y);
        }
    const auto tight = view.linear(raw);
    check(tight.size() == 240*135*2);
    for (size_t i=0; i<tight.size()/2; ++i)
        check(tight[2*i] == i%240 && tight[2*i+1] == i/240);
    reject([&] { view.linear(std::span(raw).subspan(1)); });
    raw.push_back(0);
    reject([&] { view.linear(raw); });
    check(indexed_z16(image(base,257,129)).bytes == 4*65536);
    check(indexed_z16(image(base,256,128)).bytes == 65536);
    reject([&] { indexed_z16(image(0,1,1)); });
    reject([&] { indexed_z16(image(base+256,1,1)); });
    reject([&] { indexed_z16(image((Address{1}<<48)-65536,257,1)); });
    for (auto [i,bit] : std::array<std::pair<int,Word>,9>{{
             {1,1u<<20},{2,1u<<12},{3,1u<<28},{3,1u<<12},{3,1},{4,1},{5,16},{6,1},{7,1}}}) {
        auto bad = d;
        bad[i] ^= bit;
        reject([&] { indexed_z16(bad); });
    }
}

void planes(Word format) {
    constexpr Word width = 259, height = 257;
    std::array<std::optional<Word>, 0x300> cx{};
    cx[0x1a] = cx[0x1b] = cx[0x1c] = cx[0x1d] = cx[0x1e] = 0;
    cx[7] = (width - 1) | ((height - 1) << 16);
    cx[0x200] = 7 | (6 << 4) | (7 << 8);
    cx[0x10b] = 3 << 4;
    cx[0x10c] = 0xf03ca5;
    cx[0x10] = (24 << 4) | format;
    cx[0x11] = (24 << 4) | 1;
    cx[0x12] = cx[0x14] = 0x1000;
    cx[0x13] = cx[0x15] = 0x2000;
    auto layout = [&] { return indexed_depth_layout([&](Word reg) { return cx.at(reg); }, 9); };
    auto d = layout();
    auto test = [&](bool front, float z, uint8_t old) {
        return indexed_depth_test(layout(), front, z, 0.5f, old);
    };
    auto pass = test(false, 0.5f, 0x1b);
    check(pass.passed && pass.write_depth && pass.stencil == 0xab);
    auto fail = test(true, 0.25f, 0x1b);
    check(!fail.passed && !fail.write_depth && fail.stencil == 0x1b);
    auto saved = cx;
    cx[0x200] = 7 | (1 << 4) | 128 | (2 << 8) | (7 << 20);
    cx[0x10b] = 1 | (3 << 4) | (7 << 8) | (8 << 16);
    cx[0x10c] = 0x0f0fa5;
    cx[0x10d] = 0x01ff0000;
    check(test(true, 0.25f, 0x21).stencil == 0x20);
    check(test(true, 0.75f, 0x25).stencil == 0x2a);
    check(test(true, 0.25f, 0x25).passed);
    check(test(false, 0.25f, 255).stencil == 0);
    cx[0x10d] = 0xff0000;
    reject(layout);
    cx = saved;
    cx[0x203] = 1;
    check(layout().tests.depth_export);
    cx[0x203] = 2;
    reject(layout);
    cx = saved;
    cx[2] = 3 << 24;
    auto ro = test(true, 0.75f, 0x14);
    check(ro.passed && !ro.write_depth && ro.stencil == 0x14);
    cx = saved;
    cx[0x200] = 2;
    for (Word i = 0; i < 8; ++i) {
        cx[0x200] = 2 | (i << 4);
        check(test(true, 0.25f, 0).passed == bool(0xaa & (1 << i)));
        check(test(true, 0.5f, 0).passed == bool(0xcc & (1 << i)));
    }
    cx = saved;
    check(d.depth.bytes == (format == 1 ? 6 : 9) * 65536 && d.stencil.bytes == 4 * 65536);
    std::vector<uint8_t> z(d.depth.bytes, 0xac), s(d.stencil.bytes, 0xcd);
    IndexedDepthSnapshot src{z, s, {}};
    auto rows = indexed_depth_decode(d, src);
    for (size_t i = 0; i < rows.depth.size(); ++i) rows.depth[i] = uint8_t(i * 61 + i / 127);
    for (size_t i = 0; i < rows.stencil.size(); ++i) rows.stencil[i] = uint8_t(i * 31);
    auto written = indexed_depth_writeback(d, src, rows.depth, rows.stencil);
    auto back = indexed_depth_decode(d, {written.depth, written.stencil, {}});
    check(rows.depth == back.depth && rows.stencil == back.stencil);
    check(written.depth[indexed_depth_offset(width, d.element, width, 0)] == 0xac);
    check(written.stencil[indexed_depth_offset(width, 1, 0, height)] == 0xcd);
    reject([&] { indexed_depth_decode(d, {src.depth.subspan(1), s, {}}); });
    reject([&] { indexed_depth_writeback(d, src, {}, s); });
    cx[2] = 3u << 24;
    reject([&] { indexed_depth_writeback(layout(), src, rows.depth, {}); });
    reject([&] { indexed_depth_writeback(layout(), src, {}, rows.stencil); });
    cx[2] = 0;
    cx[0x10] = *cx[0x10] | (1u << 29);
    cx[5] = 0x9000;
    cx[0xb] = 0x3f800000;
    cx[0xa] = 0x7b;
    d = layout();
    check(d.htile.bytes == 32768 && d.stencil_keys);
    std::vector<uint8_t> keys(d.htile.bytes);
    src.htile = keys;
    reject([&] { indexed_depth_decode(d, src); });
    src.current_fill = true;
    rows = indexed_depth_decode(d, src);
    check(rows.stencil.back() == 0x7b && rows.depth.back() == (format == 1 ? 255 : 63));
    auto first = indexed_depth_writeback(d, src, rows.depth, {});
    check(first.stencil.empty() && first.htile[0] == 15 && first.htile[1] == 0xf0);
    reject([&] { indexed_depth_decode(d, {first.depth, s, first.htile}); });
    auto second = indexed_depth_writeback(d, {first.depth, s, first.htile, true}, {}, rows.stencil);
    check(second.depth.empty() && second.htile[0] == 255 && second.htile[1] == 0xf3);
    back = indexed_depth_decode(d, {first.depth, second.stencil, second.htile});
    check(rows.depth == back.depth && rows.stencil == back.stencil);
    reject([&] { indexed_depth_decode(d, {z, s, src.htile.subspan(4), true}); });
    if (format == 1) {
        auto fractional = d;
        fractional.clear_bits = 0x3f000000;
        reject([&] { indexed_depth_decode(fractional, src); });
    }
    keys[keys.size() - 4] = 1;
    reject([&] { indexed_depth_decode(d, src); });
    keys[keys.size() - 4] = 0;
    auto original = cx;
    cx[0x11] = *cx[0x11] | (1u << 29);
    cx[0xb].reset();
    auto separate = layout();
    std::vector<uint8_t> zeros(z.size());
    IndexedDepthSnapshot matched{zeros, s, keys};
    auto decoded = indexed_depth_decode(separate, matched);
    check(decoded.depth == std::vector<uint8_t>(decoded.depth.size()) && decoded.stencil.front() == 0xcd);
    auto published = indexed_depth_writeback(separate, matched, decoded.depth, {});
    check(published.htile[2] == 0xfc && published.stencil.empty());
    zeros.back() = 1;
    reject([&] { indexed_depth_decode(separate, matched); });
    zeros.back() = 0;
    keys.back() = 1;
    reject([&] { indexed_depth_decode(separate, matched); });
    keys.back() = 0;
    cx = original;
    reject([&] { indexed_depth_decode(layout(), matched); });
    cx[0x11] = 1u << 29;
    cx[0x200] = 6;
    d = layout();
    src.stencil = {};
    auto only = indexed_depth_writeback(d, src, rows.depth, {});
    check(only.htile[2] == 0xfc && only.htile[3] == 255);
    check(indexed_depth_decode(d, {only.depth, {}, only.htile}).depth == rows.depth);
    cx[7] = 1024 | (512 << 16);
    check(layout().htile.bytes == 4 * 32768);
    cx[7] = 0;
    auto bad = [&](Word reg, std::optional<Word> value) {
        auto saved = cx[reg];
        cx[reg] = value;
        reject(layout);
        cx[reg] = saved;
    };
    bad(5, cx[0x12]);
    bad(0x10, *cx[0x10] | 4);
    bad(0x10, *cx[0x10] | 0x1000);
    bad(0x10, *cx[0x10] | 0x10000);
    bad(0x10, 0x182);
    bad(0x1a, 256);
    bad(0x14, 0x4000);
    bad(2, 1);
    bad(0, 1);
    bad(7, {});
}
}

int main() {
    for (auto b : {1u, 2u, 4u}) offsets(b);
    sampled_z16();
    planes(1);
    planes(3);
}
