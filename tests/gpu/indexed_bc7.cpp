#include "gpu/indexed_bc7.hpp"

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

int main() {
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
