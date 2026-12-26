#include "gpu/indexed_bc7.hpp"
#include "gpu/indexed_mip.hpp"

#include <array>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
constexpr Address address = (Address{0xab} << 40) | 0x10000;
constexpr size_t tile = 65536;

constexpr std::array<Word,8> descriptor(Word width, Word height, Word layers, Address base = address) {
    return {Word(base >> 8), Word(base >> 40) | (181u << 20) | ((width-1) << 30),
            ((width-1) >> 2) | ((height-1) << 14), 0xd0900fac, layers-1, 0x700000, 0, 0};
}

void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed BC7 mismatch");
}

void reject(std::string_view reason, std::span<const Word> d, std::span<const Snapshot> memory = {}) {
    try { (void)indexed_bc7(d,memory); }
    catch (const Error& e) { check(reason == e.reason); return; }
    throw std::runtime_error("invalid BC7 input accepted");
}
}

namespace {
void full_chain(IndexedMipFormat format) {
    const bool bgra = format == IndexedMipFormat::bgra8_unorm;
    const bool bc7 = format == IndexedMipFormat::bc7_srgb;
    const Word side = bc7 ? 2048 : 256, last = bc7 ? 11 : 8;
    auto d = descriptor(side,side,1);
    d[1] ^= (181u ^ (bgra ? 56u : bc7 ? 182u : 177u)) << 20;
    d[3] = bgra ? 0x90980f2e : bc7 ? 0x909b0fac : 0x9098022c;
    d[5] |= last << 4;
    const auto layout = indexed_mip_layout(d);
    check(layout.format == format && layout.width == side && layout.height == side &&
          layout.address == address && layout.levels == last+1 &&
          layout.bytes == tile*(bgra ? 6 : bc7 ? 86 : 2));
    // Independent physical starts from the Standard64KB tail table.
    constexpr size_t tail[] = {32768,16384,8192,4096,2048,1536,1280,1024};
    constexpr size_t blocks[] = {22,6,2,1};
    const Word first_tail = bgra ? 2 : bc7 ? 4 : 1;
    std::vector<uint8_t> raw(layout.bytes,0xcc);
    const Word stride = bgra ? 4 : 16, block = bgra ? 128 : 64;
    const auto elements = [&](Word level) { return std::max(1u,(bgra ? side : side/4)>>level); };
    // Populate a shared allocation with distinct endpoints on every mip,
    // including three single-block BC levels, so tail aliases cannot pass.
    for (Word level=0; level<=last; ++level) {
        const auto n = elements(level);
        const auto begin = level < first_tail ? tile*blocks[4-first_tail+level] : tail[level-first_tail];
        for (Word b=0; b<stride; ++b) raw[begin+b] = uint8_t(1+13*level+b);
        if (n>1) {
            raw[begin+(bgra ? 4 : 64)] = uint8_t(101+level);
            raw[begin+16] = uint8_t(151+level);
        }
        if (n>=block) raw[begin+n*n*stride-1] = uint8_t(201+level);
        if (n>block) {
            raw[begin+tile] = uint8_t(71+level);
            raw[begin+tile*(n/block)] = uint8_t(81+level);
        }
    }
    for (Word level=0; level<=last; ++level) {
        const auto n = elements(level);
        const auto data = indexed_mip_level(layout,raw,level);
        check(data.size() == size_t(n)*n*stride);
        for (Word b=0; b<stride; ++b) check(data[b] == 1+13*level+b);
        if (n>1) check(data[stride] == 101+level && data[n*stride] == 151+level);
        if (n>=block) check(data.back() == 201+level);
        if (n>block) check(data[block*stride] == 71+level && data[block*n*stride] == 81+level);
    }
    auto invalid = [&](auto f, std::string_view reason) {
        try { f(); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted invalid mip chain");
    };
    for (size_t i=0; i<8; ++i) {
        auto bad = d;
        bad[i] ^= i == 1 ? 1u<<20 : 1u;
        invalid([&]{ indexed_mip_layout(bad); },i ? "unsupported_indexed_mip" : "invalid_indexed_mip_base");
    }
    invalid([&]{ indexed_mip_level(layout,raw,last+1); },"invalid_indexed_mip_level");
    raw.pop_back();
    invalid([&]{ indexed_mip_level(layout,raw,0); },"invalid_indexed_mip_level");
}
}

int main() {
    full_chain(IndexedMipFormat::bgra8_unorm);
    full_chain(IndexedMipFormat::bc5_unorm);
    full_chain(IndexedMipFormat::bc7_srgb);
    constexpr auto d = descriptor(257,259,2);
    // One full tile and three partially occupied tiles in each slice.
    // Fill in physical order, inverting the pinned byte-bit permutation.
    constexpr std::array<unsigned,6> xb{6,7,9,11,13,15}, yb{4,5,8,10,12,14};
    std::vector<uint8_t> tiled(8*tile,0xcc);
    for (size_t t = 0; t < 8; ++t)
        for (Word p = 0; p < tile; p += 16) {
            Word x = (t % 2)*64, y = ((t/2) % 2)*64;
            for (Word i = 0; i < 6; ++i) {
                x |= ((p >> xb[i]) & 1) << i;
                y |= ((p >> yb[i]) & 1) << i;
            }
            if (x >= 65 || y >= 65) continue;
            for (Word i = 0; i < 16; ++i)
                tiled[t*tile+p+i] = uint8_t((i % 2 ? y : x) + i + (t/4)*128);
        }
    const std::array memory{Snapshot{address,tiled}};
    const auto image = indexed_bc7(d,memory);
    check(image.width == 257 && image.height == 259 && image.layers == 2 && !image.srgb);
    check(image.linear.size() == 2*65*65*16);
    size_t at = 0;
    for (Word layer = 0; layer < 2; ++layer)
        for (Word y = 0; y < 65; ++y)
            for (Word x = 0; x < 65; ++x)
                for (Word i = 0; i < 16; ++i)
                    check(image.linear[at++] == uint8_t((i % 2 ? y : x) + i + layer*128));
    const auto tiny = indexed_bc7(descriptor(1,1,1),memory);
    check(tiny.linear.size() == 16 && std::equal(tiny.linear.begin(),tiny.linear.end(),tiled.begin()));

    const std::array short_view{Snapshot{address,std::span(tiled).first(tiled.size()-1)}};
    reject("missing_range",d,short_view);
    const std::array split{Snapshot{address,std::span(tiled).first(tile)},
                           Snapshot{address+tile,std::span(tiled).subspan(tile)}};
    reject("missing_range",d,split);
    const std::array duplicate{memory[0],split[1]};
    reject("overlapping_snapshot",d,duplicate);
    reject("invalid_indexed_bc7_base",descriptor(4,4,1,0));
    reject("invalid_indexed_bc7_base",descriptor(4,4,1,address+256));
    reject("buffer_overflow",descriptor(1,1,2,(Address{1} << 48)-tile));
    reject("indexed_bc7_budget",descriptor(16384,16384,8192));
    constexpr auto invalid = "unsupported_indexed_bc7";
    reject(invalid,std::span(d).first(7));
    reject(invalid,std::array<Word,9>{});
    auto change = [&](size_t index, Word bits) {
        auto bad = d;
        bad[index] ^= bits;
        reject(invalid,bad);
    };
    change(1,(181u ^ 182u) << 20); // sRGB is a separate format.
    change(1,1u << 8);
    change(2,1u << 12);
    change(2,1u << 28);
    change(3,1);
    change(3,1u << 16);
    change(3,1u << 20);
    change(3,1u << 28);
    change(4,1u << 16);
    change(5,1u << 4);
    change(6,1);
    change(7,1);
}
