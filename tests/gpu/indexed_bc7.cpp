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

// Independent starts in 64 KiB tiles and bit positions from the
// Standard4KB and Standard64KB thin layouts. Inspect every block.
void compressed_view(IndexedMipFormat format, Word control, Word format_id, Word width,
                     size_t bytes, std::span<const size_t> starts, Word height = 0) {
    if (!height) height = width;
    auto d = descriptor(width,height,1);
    d[1] ^= (181u ^ format_id) << 20;
    d[3] = control;
    d[5] |= Word(starts.size()-1) << 4;
    const auto layout = indexed_mip_layout(d);
    check(indexed_mip_control(control) && layout.format == format && layout.levels == starts.size() &&
          layout.bytes == bytes && layout.width == width && layout.height == height);
    std::vector<uint8_t> raw(bytes);
    for (size_t i=0; i<bytes; ++i)
        raw[i] = uint8_t((i*17) ^ (i>>6) ^ (i>>12) ^ (i>>18));
    const bool bc1 = format_id == 169 || format_id == 170;
    constexpr Word x8[]{3,6,7,9,11,13,15}, x16[]{6,7,9,11,13,15}, ybits[]{4,5,8,10,12,14};
    const Word stride = bc1 ? 8 : 16;
    const Word tw = layout.tile_mode == 1 ? 8 : layout.tile_mode == 5 ? (bc1 ? 32 : 16) : bc1 ? 128 : 64;
    const Word th = layout.tile_mode == 1 ? 4 : layout.tile_mode == 5 ? 16 : 64;
    for (Word i=0; i<starts.size(); ++i) {
        const auto data = indexed_mip_level(layout,raw,i);
        const Word n = std::max(1u,width>>(i+2));
        const Word rows = std::max(1u,height>>(i+2));
        check(data.size() == size_t(n)*rows*stride);
        for (Word y=0; y<rows; ++y) for (Word x=0; x<n; ++x) {
            size_t offset = starts[i] + (y/th*((n+tw-1)/tw)+x/tw)*tw*th*stride;
            for (Word bit=0; (1u<<bit)<tw; ++bit)
                offset += (((x>>bit)&1u) << (bc1 ? x8[bit] : x16[bit]));
            for (Word bit=0; (1u<<bit)<th; ++bit)
                offset += (((y>>bit)&1u) << ybits[bit]);
            check(offset+stride <= bytes && !std::memcmp(data.data()+(y*n+x)*stride,raw.data()+offset,stride));
        }
    }
    for (size_t i=0; i<8; ++i) {
        auto bad = d;
        bad[i] ^= i == 1 ? 1u<<20 : 1u;
        try { (void)indexed_mip_layout(bad); }
        catch (const Error&) { continue; }
        throw std::runtime_error("invalid compressed view accepted");
    }
    raw.pop_back();
    try { (void)indexed_mip_level(layout,raw,0); }
    catch (const Error& e) { check(std::string_view(e.reason) == "invalid_indexed_mip_level"); return; }
    throw std::runtime_error("truncated compressed view accepted");
}

void rectangular_half4() {
    constexpr Word width = 120, height = 68;
    constexpr Address base = address + 4096; // Preserve Standard4KB base bits.
    auto d = descriptor(width,height,1,base);
    d[1] ^= (181u^71u)<<20;
    d[3] = 0x90500fac;
    const auto layout = indexed_mip_layout(d);
    check(layout.format == IndexedMipFormat::rgba16_float && layout.address == base &&
          layout.width == width && layout.height == height && layout.tile_mode == 5 &&
          layout.levels == 1 && layout.bytes == 4*5*4096);

    // Each padded 32x16 tile holds 512 half4 texels. Encode the physical
    // texel index and distinct component bytes so no two texels compare equal.
    std::vector<uint8_t> raw(layout.bytes);
    for (size_t off=0; off<raw.size(); off+=8)
        for (size_t b=0; b<8; ++b)
            raw[off+b] = uint8_t(((off/8) >> (8*(b%2))) + b*29);
    const auto linear = indexed_mip_level(layout,raw,0);
    check(linear.size() == width*height*8);
    constexpr Word xbits[]{3,6,7,9,11}, ybits[]{4,5,8,10};
    for (Word y=0; y<height; ++y) for (Word x=0; x<width; ++x) {
        size_t offset = (y/16*4+x/32)*4096;
        for (Word bit=0; bit<5; ++bit) offset += ((x>>bit)&1u)<<xbits[bit];
        for (Word bit=0; bit<4; ++bit) offset += ((y>>bit)&1u)<<ybits[bit];
        check(offset+8 <= raw.size() && !std::memcmp(linear.data()+(y*width+x)*8,raw.data()+offset,8));
    }
    auto invalid = [&](auto f, std::string_view reason) {
        try { f(); }
        catch (const Error& e) { check(e.reason == reason); return; }
        throw std::runtime_error("accepted invalid half4 view");
    };
    for (auto control : {0x90500f2eu,0x90900facu,0x90510facu}) {
        auto bad = d;
        bad[3] = control;
        invalid([&]{ indexed_mip_layout(bad); },"unsupported_indexed_mip");
    }
    auto bad = d;
    bad[5] |= 0x10;
    invalid([&]{ indexed_mip_layout(bad); },"unsupported_indexed_mip");
    bad[3] = 0x90510fac;
    invalid([&]{ indexed_mip_layout(bad); },"unsupported_indexed_mip");
    bad = d;
    bad[0] += 1;
    invalid([&]{ indexed_mip_layout(bad); },"invalid_indexed_mip_base");
    invalid([&]{ indexed_mip_level(layout,raw,1); },"invalid_indexed_mip_level");
    raw.pop_back();
    invalid([&]{ indexed_mip_level(layout,raw,0); },"invalid_indexed_mip_level");
}

void rectangular_bgra_srgb() {
    auto make = [](Word width,Word height) {
        auto d = descriptor(width,height,1);
        d[1] ^= (181u^130u)<<20;
        d[3] = 0x909b0f2e;
        d[5] = 0x7000b0;
        return d;
    };
    const auto d = make(2048,256);
    const auto layout = indexed_mip_layout(d);
    check(layout.format == IndexedMipFormat::bgra8_srgb && layout.address == address &&
          layout.width == 2048 && layout.height == 256 && layout.tile_mode == 9 &&
          layout.levels == 12 && layout.bytes == 48*tile);
    // Reverse-padded 128x128 tiles followed logically by the seven tail
    // origins of kMipTailThin64KB[2]. The last four levels are one row.
    constexpr size_t starts[]{16*tile,8*tile,4*tile,2*tile,tile,32768,16384,8192,4096,2048,1536,1280};
    std::vector<uint8_t> bytes(layout.bytes);
    for (Word i=0; i<layout.levels; ++i) {
        bytes[starts[i]] = uint8_t(i+1);
        bytes[starts[i]+3] = uint8_t(90+i);
    }
    bytes[17*tile] = 211;
    bytes[32*tile] = 212;
    bytes[48*tile-1] = 213;
    for (Word i=0; i<layout.levels; ++i) {
        const auto linear = indexed_mip_level(layout,bytes,i);
        check(linear.size() == 4*(2048u>>i)*std::max(1u,256u>>i) &&
              linear.front() == i+1 && linear[3] == 90+i);
        if (!i) check(linear[128*4] == 211 && linear[128*2048*4] == 212 && linear.back() == 213);
    }
    // Swapping the axes changes tail entry to level four (16 x 128).
    const auto tall = indexed_mip_layout(make(256,2048));
    check(tall.bytes == 47*tile);
    bytes.resize(tall.bytes);
    bytes[32768] = 81;
    const auto first_tail = indexed_mip_level(tall,bytes,4);
    check(first_tail.size() == 16*128*4 && first_tail.front() == 81);
    for (auto bad : {make(2048,255),make(1024,256),make(256,2047)}) {
        try { (void)indexed_mip_layout(bad); }
        catch (const Error& e) { check(std::string_view(e.reason) == "unsupported_indexed_mip"); continue; }
        throw std::runtime_error("accepted invalid rectangular mip shape");
    }
    try { (void)indexed_mip_level(layout,bytes,11); }
    catch (const Error& e) { check(std::string_view(e.reason) == "invalid_indexed_mip_level"); return; }
    throw std::runtime_error("accepted short rectangular backing");
}

void bgra_srgb() {
    auto d = descriptor(64,64,1);
    d[1] ^= (181u^130u)<<20;
    d[3] = 0x90560f2e;
    d[5] = 0x700060;
    const auto layout = indexed_mip_layout(d);
    check(layout.format == IndexedMipFormat::bgra8_srgb && layout.bytes == 24576 &&
          layout.levels == 7 && layout.tile_mode == 5);
    constexpr size_t starts[]{8192,4096,2048,1536,1280,1024,768};
    std::vector<uint8_t> bytes(layout.bytes);
    for (Word i=0; i<layout.levels; ++i) {
        bytes[starts[i]] = i+1;
        bytes[starts[i]+3] = i+91;
        if (i<6) bytes[starts[i]+16] = i+131;
    }
    for (Word i=0; i<layout.levels; ++i) {
        const auto data = indexed_mip_level(layout,bytes,i);
        check(data.size() == 4*(64u>>i)*(64u>>i) && data[0] == i+1 && data[3] == i+91);
        if (i<6) check(data[4*(64>>i)] == i+131);
    }
    auto single = d;
    single[3] = 0x90500f2e;
    single[5] = 0x700000;
    const auto level = indexed_mip_layout(single);
    check(level.format == IndexedMipFormat::bgra8_srgb && level.levels == 1 &&
          level.bytes == 16384 && level.tile_mode == 5);
    std::vector<uint8_t> tiles(level.bytes);
    for (Word i=0; i<4; ++i) tiles[4096*i+3] = 41+i;
    const auto flat = indexed_mip_level(level,tiles,0);
    for (Word i=0; i<4; ++i)
        check(flat[((i/2)*32*64+(i%2)*32)*4+3] == 41+i);
    single[0] += 16;
    check(indexed_mip_layout(single).address == level.address + 4096);
    ++single[0];
    bool misaligned = false;
    try { (void)indexed_mip_layout(single); }
    catch (const Error& e) { misaligned = std::string_view(e.reason) == "invalid_indexed_mip_base"; }
    check(misaligned);
    --single[0];
    single[5] = d[5];
    bool stale_tail = false;
    try { (void)indexed_mip_layout(single); } catch (const Error&) { stale_tail = true; }
    check(stale_tail);
    auto bad = layout;
    bad.tile_mode = 9;
    bool rejected = false;
    try { (void)indexed_mip_level(bad,bytes,0); } catch (const Error&) { rejected = true; }
    check(rejected);
    for (Word format : {56u,130u}) {
        auto mip = descriptor(1024,1024,1);
        mip[1] ^= (181u^format)<<20;
        mip[3] = 0x909a0f2e;
        mip[5] = 0x7000a0;
        const auto full = indexed_mip_layout(mip);
        check(full.bytes == 86*tile && full.levels == 11 && full.tile_mode == 9 &&
              full.format == (format==56 ? IndexedMipFormat::bgra8_unorm : IndexedMipFormat::bgra8_srgb));
        mip[2] ^= 1u<<14;
        rejected = false;
        try { (void)indexed_mip_layout(mip); } catch (const Error&) { rejected = true; }
        check(rejected);
    }
    auto wide = descriptor(4096,4096,1);
    wide[1] ^= (181u^56u)<<20;
    wide[3] = 0x909c0f2e;
    wide[5] = 0x7000c0;
    check(indexed_mip_layout(wide).bytes == 1366*tile);
    for (Word other : {0x90100fac,0x90100f2e,0x90970f2e,0x90990f2e,0x90900f2e,0x909d0fac})
        check(!indexed_mip_control(other));
}

int main() {
    rectangular_half4();
    rectangular_bgra_srgb();
    bgra_srgb();
    constexpr size_t single[]{0};
    constexpr size_t bc1[]{43*tile,11*tile,3*tile,tile,32768,16384,8192,4096,2048,1536,1280,1024,768};
    constexpr size_t bc5[]{86*tile,22*tile,6*tile,2*tile,tile,32768,16384,8192,4096,2048,1536,1280,1024};
    // 4 KiB tiles of 16x16 BC3 blocks, with six levels sharing tile zero.
    constexpr size_t bc3_4k[]{24576,8192,4096,2048,1536,1280,1024,768,512};
    compressed_view(IndexedMipFormat::bc3_srgb,0x90580fac,174,256,22*4096,bc3_4k);
    compressed_view(IndexedMipFormat::bc3_srgb,0x90570fac,174,128,6*4096,std::span(bc3_4k).subspan(1));
    // Eight columns by sixteen rows fit wholly in the thin tail.
    // Transposing the blocks needs one additional tile for level zero.
    constexpr size_t tall_bc3[]{2048,1536,1280,1024,768,512,256};
    compressed_view(IndexedMipFormat::bc3_srgb,0x90560fac,174,32,4096,tall_bc3,64);
    compressed_view(IndexedMipFormat::bc3_srgb,0x90560fac,174,64,8192,std::span(bc3_4k).subspan(2),32);
    constexpr size_t tiny_bc1[]{1280,1024,768,512,256,0};
    compressed_view(IndexedMipFormat::bc1_srgb,0x90150fac,170,32,1792,tiny_bc1);
    compressed_view(IndexedMipFormat::bc1_unorm,0x909b0fac,169,2048,43*tile,std::span(bc1).subspan(1));
    compressed_view(IndexedMipFormat::bc3_srgb,0x90990fac,174,512,6*tile,std::span(bc5).subspan(3));
    compressed_view(IndexedMipFormat::bc6h_ufloat,0x90900fac,179,512,4*tile,single);
    compressed_view(IndexedMipFormat::bc1_srgb,0x90500fac,170,128,8192,single);
    compressed_view(IndexedMipFormat::bc3_srgb,0x90900fac,174,4096,256*tile,single);
    compressed_view(IndexedMipFormat::bc1_srgb,0x909c0fac,170,4096,171*tile,bc1);
    compressed_view(IndexedMipFormat::bc5_unorm,0x909c022c,177,4096,342*tile,bc5);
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
