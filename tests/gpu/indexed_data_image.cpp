#include "gpu/indexed_data_image.hpp"
#include "gpu/indexed_small_texture.hpp"
#include "gpu/indexed_r16_mip.hpp"
#include "gpu/indexed_sampled_volume.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed data image mismatch");
}

void reject(std::string_view reason, auto op) {
    try { op(); }
    catch (const Error& e) { check(e.reason == reason); return; }
    throw std::runtime_error("unsupported data image accepted");
}

using Descriptor = std::array<Word,8>;
constexpr Address base = 0x12000040000;
Descriptor image(Word width, Word height, Word format, Word control) {
    return {Word(base>>8),Word(base>>40)|(format<<20)|((width-1)<<30),
            ((height-1)<<14)|((width-1)>>2),control,0,0x700000,0,0};
}

void r16_mip_views() {
    auto d = image(2048,2048,13,0x90900204);
    d[5] = 0x7000a0;
    // Independent byte positions from TextureTiling.cpp's thin 64 KiB
    // two-byte tail origins and TextureDetile.comp's address bit equations.
    constexpr size_t starts[]{0x2b0000,0xb0000,0x30000,0x10000,0x8000,0x4000,
                              0x2000,0x1000,0x800,0x600,0x500};
    constexpr size_t bytes = 0xab0000;
    std::vector<bool> occupied(bytes/128);
    for (Word level=0; level<=10; ++level) {
        d[3] = 0x90900204u | (level*0x11000);
        const auto mip = indexed_r16_mip(d);
        const Word side = 2048u >> level;
        check(mip.address==base && mip.bytes==bytes && mip.level==level &&
              mip.width==side && mip.height==side && mip.offset(0,0)==starts[level]);
        check(indexed_r16_mip(base,level).offset(0,0)==starts[level]);
        // Every 8x8 cell has one aligned 128-byte slot, even in the tail.
        for (Word y=0; y<side; y+=8)
            for (Word x=0; x<side; x+=8) {
                const auto begin = mip.offset(x,y);
                check(begin%128==0 && begin<bytes && !occupied[begin/128]);
                occupied[begin/128] = true;
                const Word last = std::min(7u,side-1);
                check(mip.offset(x+last,y+last)==begin+last*18);
            }
        reject("invalid_indexed_r16_mip_coordinates",[&]{ mip.offset(side,0); });
        reject("invalid_indexed_r16_mip_coordinates",[&]{ mip.offset(0,side); });
    }
    auto chain = image(2048,2048,13,0x909a0204);
    chain[5] = 0x7000a0;
    const auto layout = indexed_r16_chain(chain);
    check(layout.level==0 && layout.width==2048 && layout.bytes==bytes && layout.address==base);
    reject("unsupported_indexed_r16_mip",[&]{ indexed_r16_mip(chain); });
    reject("unsupported_indexed_r16_chain",[&]{ indexed_r16_chain(d); });
    chain[5] ^= 16;
    reject("unsupported_indexed_r16_chain",[&]{ indexed_r16_chain(chain); });
    auto cube = image(1,1,56,0xb0100f2e);
    cube[4] = 5;
    const auto faces = indexed_unit_bgra_cube(cube);
    check(faces.address==base && faces.bytes==1536);
    for (size_t i=1; i<8; ++i) {
        auto bad = cube;
        bad[i] ^= 1u << (i==1 ? 20 : 0);
        reject("unsupported_unit_bgra_cube",[&]{ indexed_unit_bgra_cube(bad); });
    }
    const auto full = indexed_r16_mip(base,0);
    check(full.offset(255,127)==starts[0]+65534 && full.offset(256,0)==starts[0]+65536 &&
          full.offset(0,128)==starts[0]+8*65536 && full.offset(2047,2047)==bytes-2);
    for (auto [i,bits] : std::array<std::pair<Word,Word>,10>{{
             {1,1u<<20},{2,1},{3,1},{3,1u<<12},{3,1u<<16},{3,0x11000},
             {4,1},{5,16},{6,1},{7,1}}}) {
        auto invalid = d;
        invalid[i] ^= bits;
        reject("unsupported_indexed_r16_mip",[&]{ indexed_r16_mip(invalid); });
    }
    reject("unsupported_indexed_r16_mip",[&]{ indexed_r16_mip(std::span(d).first(7)); });
    reject("invalid_indexed_r16_mip",[&]{ indexed_r16_mip(base+256,0); });
    reject("invalid_indexed_r16_mip",[&]{ indexed_r16_mip(0,0); });
    reject("invalid_indexed_r16_mip",[&]{ indexed_r16_mip(base,11); });
    reject("buffer_overflow",[&]{ indexed_r16_mip((Address{1}<<48)-65536,10); });
}

void r16_nested_mips() {
    constexpr Descriptor raw{0x12000000,0xc0d00000,0xffc0ff,0x90900204,0,0x700090,0,0};
    constexpr Address address = 0x1200000000ull;
    constexpr size_t bytes = 43*65536;
    auto chain = raw;
    chain[3] = 0x90990204;
    const auto layout = indexed_r16_chain(chain);
    check(layout.address == address && layout.level == 0 && layout.width == 1024 &&
          layout.height == 1024 && layout.bytes == bytes && layout.offset(1023,1023) == bytes-2);
    // The smaller allocation is the exact prefix of the existing 2048 layout.
    // Compare every cell and the corners of sub-cell levels in the shared tail.
    for (Word level=0; level<=9; ++level) {
        auto d = raw;
        d[3] |= level*0x11000;
        const auto selected = indexed_r16_mip(d);
        const auto sibling = indexed_r16_mip(address,level,layout.bytes);
        const auto nested = indexed_r16_mip(address,level+1);
        const Word side = 1024u >> level;
        check(selected.address == address && selected.bytes == bytes && selected.level == level &&
              selected.width == side && selected.height == side && sibling.width == side &&
              sibling.height == side && sibling.level == level && sibling.bytes == bytes);
        for (Word y=0; y<side; y+=8)
            for (Word x=0; x<side; x+=8) {
                const auto offset = nested.offset(x,y);
                check(offset < bytes && selected.offset(x,y) == offset && sibling.offset(x,y) == offset);
            }
        check(selected.offset(side-1,side-1) == nested.offset(side-1,side-1));
        reject("invalid_indexed_r16_mip_coordinates",[&]{ selected.offset(side,0); });
    }
    reject("unsupported_indexed_r16_mip",[&]{ indexed_r16_mip(chain); });
    reject("unsupported_indexed_r16_chain",[&]{ indexed_r16_chain(raw); });
    // Mark only level 8 in the shared tail, checking both adjacent levels
    // and the padding against independent byte positions.
    std::vector<uint8_t> tail(65536,0xa5);
    const auto selected = indexed_r16_mip(address,8,bytes);
    for (Word y=0; y<4; ++y)
        for (Word x=0; x<4; ++x) {
            const auto offset = selected.offset(x,y);
            check(offset == 0x600+y*16+x*2);
            tail.at(offset) = tail.at(offset+1) = 0x44;
        }
    check(std::ranges::count(tail,0xa5) == 65536-32);
    for (Word level : {7u,9u}) {
        const auto adjacent = indexed_r16_mip(address,level,bytes);
        for (Word y=0; y<adjacent.height; ++y)
            for (Word x=0; x<adjacent.width; ++x) {
                const auto offset = adjacent.offset(x,y);
                check(tail.at(offset) == 0xa5 && tail.at(offset+1) == 0xa5);
            }
    }
    reject("invalid_indexed_r16_mip",[&]{ indexed_r16_mip(address,10,bytes); });
    reject("invalid_indexed_r16_mip",[&]{ indexed_r16_mip(address,0,bytes-65536); });
    for (auto [i,value] : std::array<std::pair<Word,Word>,4>{{
             {2,0x1ffc1ff},{2,0xffc1ff},{5,0x7000a0},{5,0x700080}}}) {
        auto bad = raw;
        bad[i] = value;
        reject("unsupported_indexed_r16_mip",[&]{ indexed_r16_mip(bad); });
        bad[3] = chain[3];
        reject("unsupported_indexed_r16_chain",[&]{ indexed_r16_chain(bad); });
    }
    chain[3] = 0x909a0204;
    reject("unsupported_indexed_r16_chain",[&]{ indexed_r16_chain(chain); });
}

void small_r8() {
    // Include partial right/bottom tiles and a 4 KiB (but not 64 KiB) base.
    constexpr Word w = 131, h = 71;
    auto d = image(w,h,1,0x90500204);
    d[0] += 16;
    const auto view = indexed_small_texture_layout(d);
    check(indexed_small_texture_control(d[3]) && !indexed_unorm_array_control(d[3]));
    check(view.address == base+4096 && view.width == w && view.height == h &&
          view.layers == 1 && view.block_width == 64 && view.bytes == 6*4096);
    std::vector<uint8_t> tiled(view.bytes,0xff);
    // Independent inverse mapping of the eight 16x32 cells in each tile.
    for (Word tile=0; tile<6; ++tile)
        for (Word cell=0; cell<8; ++cell)
            for (Word i=0; i<512; ++i) {
                const Word x = 64*(tile%3) + 32*(cell/4) + 16*(cell%2) + i%16;
                const Word y = 64*(tile/3) + 32*((cell/2)%2) + i/16;
                if (x<w && y<h) tiled[tile*4096 + cell*512 + i] = uint8_t((x+19*y)%251);
            }
    const std::array memory{Snapshot{view.address,tiled}};
    const auto result = indexed_small_texture(d,memory);
    check(result.width == w && result.height == h && result.layers == 1 && !result.rg &&
          result.texel_bytes == 1 && result.linear.size() == w*h && d[3] == 0x90500204);
    for (Word y=0; y<h; ++y)
        for (Word x=0; x<w; ++x)
            check(result.linear[y*w+x] == (x+19*y)%251);

    reject("missing_range",[&] { indexed_small_texture(d,{}); });
    reject("missing_range",[&] {
        indexed_small_texture(d,std::array{Snapshot{view.address,std::span(tiled).first(view.bytes-1)}});
    });
    auto bad = [&](Word index, Word bits, std::string_view reason) {
        auto copy = d;
        copy[index] ^= bits;
        reject(reason,[&] { indexed_small_texture_layout(copy); });
    };
    bad(0,1,"invalid_indexed_unorm_array_base");
    bad(1,(1u^7u)<<20,"unsupported_indexed_small_texture");
    bad(2,1<<12,"unsupported_indexed_unorm_array");
    bad(3,1u<<30,"unsupported_indexed_small_texture");
    bad(3,1u<<16,"unsupported_indexed_small_texture");
    bad(4,1,"unsupported_indexed_small_texture");
    for (Word i=5; i<8; ++i) bad(i,1,"unsupported_indexed_unorm_array");
    reject("unsupported_indexed_small_texture",[&] { indexed_small_texture_layout(std::span(d).first(7)); });
    check(indexed_small_texture_layout(image(1,1,1,0x90500204)).bytes == 4096);
}

void alpha_r8() {
    const auto d = image(1024,1024,1,0x90900800);
    const auto view = indexed_small_texture_layout(d);
    check(view.address==base && view.width==1024 && view.height==1024 && view.layers==1 &&
          view.texel_bytes==1 && view.block_width==256 && view.bytes==16*65536);
    // Independent one-hot coordinates in TextureDetile.comp's Standard64KB
    // byte equation, followed by the first texels in the next block and row.
    constexpr Word xbits[]{1,2,4,8,512,2048,8192,32768,65536};
    constexpr Word ybits[]{16,32,64,128,256,1024,4096,16384,4*65536};
    std::vector<uint8_t> tiled(view.bytes);
    for (Word i=0;i<9;++i) {
        tiled[xbits[i]]=uint8_t(1+i);
        tiled[ybits[i]]=uint8_t(17+i);
    }
    tiled.back()=255;
    const auto result=indexed_small_texture(d,std::array{Snapshot{base,tiled}});
    check(result.linear.size()==1024*1024 && result.linear.back()==255 &&
          result.texel_bytes==1 && result.layers==1 && d[3]==0x90900800);
    for (Word i=0;i<9;++i) {
        check(result.linear[1u<<i]==1+i);
        check(result.linear[1024u<<i]==17+i);
    }
    check(indexed_small_texture_layout(image(257,257,1,0x90900800)).bytes==4*65536);
    reject("missing_range",[&] {
        indexed_small_texture(d,std::array{Snapshot{base,std::span(tiled).first(view.bytes-1)}});
    });
    auto bad=d;
    bad[0]+=16; // 4 KiB alignment alone is insufficient.
    reject("invalid_indexed_unorm_array_base",[&] { indexed_small_texture_layout(bad); });
    for (const auto& invalid : {image(16,16,7,0x90900800),image(16,16,1,0x90500800),
                                image(16,16,1,0x90900204),image(16,16,1,0x90910800)})
        reject("unsupported_indexed_small_texture",[&] { indexed_small_texture_layout(invalid); });
}

void exercise(Descriptor d, IndexedDataFormat format, Word pixel, size_t size) {
    const auto view = indexed_data_image(d);
    check(indexed_data_control(d[3]) && view.address == base && view.bytes == size &&
          view.texel_bytes == pixel && view.format == format);
    // Each active texel must land at a distinct, aligned byte offset.
    std::vector<uint8_t> tiled(size,0xff), rows;
    for (Word y = 0; y < view.height; ++y)
        for (Word x = 0; x < view.width; ++x) {
            const auto at = view.offset(x,y);
            check(at % pixel == 0 && at <= size-pixel && tiled[at] == 0xff);
            for (Word i = 0; i < pixel; ++i) {
                tiled[at+i] = uint8_t((x + 17*y + 5*i) % 251);
                rows.push_back(tiled[at+i]);
            }
        }
    check(view.detile(tiled) == rows);
    reject("indexed_data_coordinates",[&] { view.offset(view.width,0); });
    reject("indexed_data_coordinates",[&] { view.offset(0,view.height); });
    tiled.pop_back();
    reject("invalid_indexed_data_snapshot",[&] { view.detile(tiled); });
    auto bad = [&](Word i, Word mask) {
        auto copy = d;
        copy[i] ^= mask;
        reject("unsupported_indexed_data_image",[&] { indexed_data_image(copy); });
    };
    bad(1,1u<<20);
    bad(1,1u<<8);
    bad(2,1u<<12);
    bad(3,1);
    bad(3,1u<<28);
    for (Word i = 4; i < 8; ++i) bad(i,1);
    if (format != IndexedDataFormat::bgra8_unorm) bad(0,1);
}
}

int main() {
    r16_mip_views();
    r16_nested_mips();
    small_r8();
    alpha_r8();
    const auto half = image(257,129,7,0x90900204);
    exercise(half,IndexedDataFormat::r16_unorm,2,4*65536);
    const auto r16 = indexed_data_image(half);
    check(r16.offset(1,1) == 18 && r16.offset(8,0) == 128 && r16.offset(0,8) == 256);
    check(r16.offset(128,64) == 0xc000 && r16.offset(255,127) == 65534);
    check(r16.offset(256,128) == 3*65536);
    const auto linear = image(65,3,56,0x90000f2e);
    exercise(linear,IndexedDataFormat::bgra8_unorm,4,3*512);
    check(indexed_data_image(linear).offset(1,2) == 1028);
    const auto bytes = image(65,33,14,0x9050022c);
    exercise(bytes,IndexedDataFormat::rg8_unorm,2,16384);
    const auto rg8 = indexed_data_image(bytes);
    check(rg8.offset(63,31)==4094 && rg8.offset(64,0)==4096 &&
          rg8.offset(0,32)==8192 && rg8.offset(64,32)==12288);
    const auto pair = image(128,32,23,0x9050022c);
    exercise(pair,IndexedDataFormat::rg16_unorm,4,16384);
    exercise(image(33,33,23,0x9050022c),IndexedDataFormat::rg16_unorm,4,16384);
    const auto rg = indexed_data_image(pair);
    check(rg.offset(4,0)==128 && rg.offset(0,8)==256 && rg.offset(31,31)==4092);
    check(rg.offset(32,0)==4096 && rg.offset(127,31)==16380);
    const auto byte_image = image(257,257,5,0x91800204);
    exercise(byte_image,IndexedDataFormat::r8_uint,1,4*65536);
    const auto r8 = indexed_data_image(byte_image);
    // Independent one-hot positions, AnyPS5 7251c7a8 equation (24,1).
    constexpr Word xbits[]{1,4,16,320,512,2048,9216,32768};
    constexpr Word ybits[]{2,8,32,256,640,1024,6144,16384};
    for (Word i = 0; i < 8; ++i) {
        check(r8.offset(1u<<i,0) == xbits[i]);
        check(r8.offset(0,1u<<i) == ybits[i]);
    }
    check(r8.offset(256,256) == 3*65536);
    auto storage = byte_image;
    storage[3] = 0xd1800204;
    const auto array = scoped_storage_array(storage);
    check(array.bytes == r8.bytes && array.offset(247,176,0) == r8.offset(247,176));
    reject("unsupported_indexed_data_image",[&] { indexed_data_image(storage); });
    reject("unsupported_scoped_storage_array",[&] { scoped_storage_array(byte_image); });
    const auto single = image(129,129,22,0x91800204);
    exercise(single,IndexedDataFormat::r32_float,4,4*65536);
    check(indexed_data_image(single).offset(128,0) == 65536);
    auto high = half;
    high[0] = 0xffffff00;
    high[1] |= 255;
    reject("buffer_overflow",[&] { indexed_data_image(high); });
    auto null = half;
    null[0] = 0;
    null[1] &= ~255u;
    reject("unsupported_indexed_data_image",[&] { indexed_data_image(null); });
    check(!indexed_data_control(0xd1800204));
}
