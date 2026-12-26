#include "gpu/indexed_depth.hpp"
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

void planes(Word format) {
    constexpr Word width = 259, height = 257;
    std::array<std::optional<Word>, 0x300> cx{};
    cx[0] = cx[2] = cx[0x1a] = cx[0x1b] = cx[0x1c] = cx[0x1d] = cx[0x1e] = 0;
    cx[7] = (width - 1) | ((height - 1) << 16);
    cx[0x200] = 7;
    cx[0x10] = (24 << 4) | format;
    cx[0x11] = (24 << 4) | 1;
    cx[0x12] = cx[0x14] = 0x1000;
    cx[0x13] = cx[0x15] = 0x2000;
    auto layout = [&] { return indexed_depth_layout([&](Word reg) { return cx.at(reg); }, 9); };
    auto d = layout();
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
    planes(1);
    planes(3);
}
