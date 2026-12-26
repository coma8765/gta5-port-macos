#include "gpu/indexed_data_image.hpp"
#include "gpu/indexed_small_texture.hpp"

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
    small_r8();
    const auto half = image(257,129,7,0x90900204);
    exercise(half,IndexedDataFormat::r16_unorm,2,4*65536);
    const auto r16 = indexed_data_image(half);
    check(r16.offset(1,1) == 18 && r16.offset(8,0) == 128 && r16.offset(0,8) == 256);
    check(r16.offset(128,64) == 0xc000 && r16.offset(255,127) == 65534);
    check(r16.offset(256,128) == 3*65536);
    const auto linear = image(65,3,56,0x90000f2e);
    exercise(linear,IndexedDataFormat::bgra8_unorm,4,3*512);
    check(indexed_data_image(linear).offset(1,2) == 1028);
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
