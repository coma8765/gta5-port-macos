#include "gpu/indexed_unorm_array.hpp"
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
constexpr Address address = (Address{0xab} << 40) | 0x10000;
using Descriptor = std::array<Word,8>;

Descriptor descriptor(Word width, Word height, Word layers, bool large, bool rg) {
    return {Word(address>>8),Word(address>>40)|((rg ? 14u : 7u)<<20)|((width-1)<<30),
            ((width-1)>>2)|((height-1)<<14), (large ? 0xd0900000u : 0xd0500000u)|(rg ? 0x22cu : 0x204u),
            layers-1,0x700000,0,0};
}

void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed unorm array mismatch");
}

void reject(std::string_view reason, std::span<const Word> d, std::span<const Snapshot> memory = {}) {
    try { (void)indexed_unorm_array(d,memory); }
    catch (const Error& e) { check(e.reason == reason); return; }
    throw std::runtime_error("invalid indexed unorm array accepted");
}

Descriptor r8(Word width, Word height, Word layers, bool large) {
    auto d = descriptor(width,height,layers,large,false);
    d[1] ^= (7u^1u)<<20;
    return d;
}

void exercise_r8(bool large) {
    const Word side = large ? 256 : 64, block = side*side;
    const Word w = side+3, h = side+1;
    const auto d = r8(w,h,2,large);
    const auto layout = indexed_unorm_array_layout(d);
    check(layout.texel_bytes == 1 && !layout.rg && layout.block_width == side &&
          layout.slice_bytes == 4*block && layout.bytes == 8*block);
    constexpr std::array<unsigned,8> xb{0,1,2,3,9,11,13,15};
    constexpr std::array<unsigned,8> yb{4,5,6,7,8,10,12,14};
    std::vector<uint8_t> tiled(layout.bytes,0xcc);
    for (Word t=0; t<8; ++t) {
        for (Word p=0; p<block; ++p) {
            Word x=(t%2)*side, y=((t/2)%2)*side;
            for (Word i=0; i<8; ++i) {
                x |= ((p>>xb[i])&1)<<i;
                y |= ((p>>yb[i])&1)<<i;
            }
            if (x<w && y<h) tiled[t*block+p] = uint8_t(x+11*y+13*(t%4)+71*(t/4));
        }
    }
    const std::array memory{Snapshot{address,tiled}};
    const auto image = indexed_unorm_array(d,memory);
    check(image.texel_bytes == 1 && !image.rg && image.linear.size() == 2*w*h);
    size_t pos = 0;
    for (Word layer=0; layer<2; ++layer)
        for (Word y=0; y<h; ++y)
            for (Word x=0; x<w; ++x)
                check(image.linear[pos++] == uint8_t(x+11*y+13*(x/side+2*(y/side))+71*layer));
    reject("missing_range",d,std::array{Snapshot{address,std::span(tiled).first(tiled.size()-1)}});
    auto bad = d;
    bad[3] ^= 0x204^0x22c;
    reject("unsupported_indexed_unorm_array",bad);
    bad = d;
    bad[1] ^= 4u<<20; // R8_UINT
    reject("unsupported_indexed_unorm_array",bad);
    bad = d;
    bad[0] |= 1;
    reject("invalid_indexed_unorm_array_base",bad);
}

Descriptor bgra(Word width, Word height, Word layers, bool large) {
    auto d = descriptor(width,height,layers,large,false);
    d[1] ^= (7u^56u)<<20;
    d[3] ^= 0x204u^0xf2eu;
    return d;
}

void exercise_bgra(bool large) {
    const Word side = large ? 128 : 32, block = side*side*4;
    const Word width = side+7, height = side+3, layers = 3;
    const auto d = bgra(width,height,layers,large);
    const auto layout = indexed_unorm_array_layout(d);
    check(indexed_unorm_array_control(d[3]) && layout.address == address && !layout.rg &&
          layout.texel_bytes == 4 && layout.block_width == side &&
          layout.slice_bytes == 4*block && layout.bytes == layers*4*block);

    // Invert the four-byte standardOffset/standard64Extra equations.
    // Cover the full first block and all partial edge blocks in each slice.
    constexpr std::array<unsigned,7> xb{2,3,7,9,11,13,15};
    constexpr std::array<unsigned,7> yb{4,5,6,8,10,12,14};
    std::vector<uint8_t> tiled(layout.bytes,0xcd);
    for (Word t=0; t<layers*4; ++t) {
        for (Word p=0; p<block; p+=4) {
            Word x = (t%2)*side, y = ((t/2)%2)*side;
            for (Word i=0; i<7; ++i) {
                x |= ((p>>xb[i])&1)<<i;
                y |= ((p>>yb[i])&1)<<i;
            }
            if (x >= width || y >= height) continue;
            tiled[t*block+p] = uint8_t(x);
            tiled[t*block+p+1] = uint8_t(y);
            tiled[t*block+p+2] = uint8_t(170+t/4);
            tiled[t*block+p+3] = uint8_t(255-x);
        }
    }
    const std::array memory{Snapshot{address,tiled}};
    const auto image = indexed_unorm_array(d,memory);
    check(image.width == width && image.height == height && image.layers == layers &&
          image.texel_bytes == 4 && !image.rg && image.linear.size() == width*height*layers*4);
    size_t pos = 0;
    for (Word layer=0; layer<layers; ++layer)
        for (Word y=0; y<height; ++y)
            for (Word x=0; x<width; ++x) {
                check(image.linear[pos++] == x);
                check(image.linear[pos++] == y);
                check(image.linear[pos++] == 170+layer);
                check(image.linear[pos++] == 255-x);
            }
    reject("missing_range",d,std::array{Snapshot{address,std::span(tiled).first(tiled.size()-1)}});
    reject("overlapping_snapshot",d,std::array{memory[0],Snapshot{address+block,std::span(tiled).first(4)}});
    for (Word format : {1u,7u,14u,130u}) {
        auto bad = d;
        bad[1] ^= (56u^format)<<20;
        reject("unsupported_indexed_unorm_array",bad);
    }
    auto bad = d;
    bad[3] ^= 0xf2e^0xfac;
    reject("unsupported_indexed_unorm_array",bad);
    bad = d;
    bad[0] |= large ? 16u : 1u;
    reject("invalid_indexed_unorm_array_base",bad);
    check(indexed_unorm_array_layout(bgra(side,side,1,large)).bytes == block);
}

void exercise(bool large, bool rg) {
    const Word bw = large ? 256 : 64, bh = bw/2, width = bw+3, height = bh+1;
    const Word block = large ? 65536 : 4096;
    const auto d = descriptor(width,height,2,large,rg);
    const auto layout = indexed_unorm_array_layout(d);
    check(indexed_unorm_array_control(d[3]) && layout.address == address &&
          layout.slice_bytes == block*4 && layout.bytes == block*8);

    // Invert the pinned standard-tile bit ordering from physical byte positions.
    constexpr std::array<unsigned,8> xb{1,2,3,7,9,11,13,15};
    constexpr std::array<unsigned,7> yb{4,5,6,8,10,12,14};
    std::vector<uint8_t> tiled(block*8,0xcc);
    for (Word t=0; t<8; ++t) {
        for (Word p=0; p<block; p+=2) {
            Word x = (t%2)*bw, y = ((t/2)%2)*bh;
            for (Word i=0; i<xb.size(); ++i) x |= ((p>>xb[i])&1)<<i;
            for (Word i=0; i<yb.size(); ++i) y |= ((p>>yb[i])&1)<<i;
            if (x >= width || y >= height) continue;
            tiled[t*block+p] = uint8_t(x+11*y);
            tiled[t*block+p+1] = uint8_t(y+3*(x>>8)+71*(t/4));
        }
    }
    const std::array memory{Snapshot{address,tiled}};
    const auto image = indexed_unorm_array(d,memory);
    check(image.width == width && image.height == height && image.layers == 2 &&
          image.rg == rg && image.texel_bytes == 2 && image.linear.size() == 4*width*height);
    size_t pos = 0;
    for (Word layer=0; layer<2; ++layer)
        for (Word y=0; y<height; ++y)
            for (Word x=0; x<width; ++x) {
                check(image.linear[pos++] == uint8_t(x+11*y));
                check(image.linear[pos++] == uint8_t(y+3*(x>>8)+71*layer));
            }
    const std::array short_memory{Snapshot{address,std::span(tiled).first(tiled.size()-1)}};
    reject("missing_range",d,short_memory);
    const std::array aliased{memory[0],Snapshot{address+block,std::span(tiled).first(2)}};
    reject("overlapping_snapshot",d,aliased);
    auto invalid = [&](Word slot, Word mask) {
        auto bad = d;
        bad[slot] ^= mask;
        reject("unsupported_indexed_unorm_array",bad);
    };
    invalid(1,1u<<8);
    invalid(1,(7^14)<<20);
    invalid(2,1u<<12);
    invalid(3,1);
    invalid(3,1u<<12);
    invalid(4,2048);
    invalid(4,1u<<16);
    for (Word i=5; i<8; ++i) invalid(i,1);
    auto bad = d;
    bad[0] |= 1;
    reject("invalid_indexed_unorm_array_base",bad);
    reject("unsupported_indexed_unorm_array",std::span(d).first<7>());
}
}

int main() {
    exercise_bgra(false);
    exercise_bgra(true);
    reject("indexed_unorm_array_budget",bgra(8192,8192,1,true));
    exercise_r8(false);
    exercise_r8(true);
    check(indexed_unorm_array_layout(r8(64,64,225,false)).bytes == 921600);
    check(indexed_unorm_array_layout(r8(1024,1024,12,true)).bytes == 12582912);
    reject("indexed_unorm_array_budget",r8(1024,1024,129,true));
    for (bool rg : {false,true}) {
        exercise(false,rg);
        exercise(true,rg);
        check(indexed_unorm_array_layout(descriptor(1024,1024,12,true,rg)).bytes == 0x1800000);
        check(indexed_unorm_array_layout(descriptor(64,64,225,false,rg)).bytes == 0x1c2000);
    }
    reject("indexed_unorm_array_budget",descriptor(16384,16384,1,true,false));
    auto high = descriptor(1,1,2,true,false);
    high[0] = 0xffffff00;
    high[1] |= 255;
    reject("buffer_overflow",high);
}
