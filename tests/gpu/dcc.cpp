#include "gpu/indexed_mip.hpp"
#include "gpu/dcc.hpp"
#include "gpu/indexed_packed_volume.hpp"
#include "gpu/indexed_float_planes.hpp"
#include "gpu/indexed_r8_dcc.hpp"
#include "gpu/indexed_copy_views.hpp"
#include "gpu/linear_color.hpp"

#include <map>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("DCC validation mismatch");
}

void reject(std::string_view reason, auto&& call) {
    try { call(); }
    catch (const Error& e) { check(e.reason == reason); return; }
    throw std::runtime_error("invalid DCC state accepted");
}

constexpr Address color = 0x123456780000, metadata = 0xab1234567000;

void copy_destinations() {
    using Image = std::array<Word,8>;
    auto image = [](Address base, Word width, Word height, Word format, Word control) {
        return Image{Word(base >> 8), Word(base >> 40) | (format << 20) | ((width-1) << 30),
                     ((width-1) >> 2) | ((height-1) << 14), control, 0, 0x700000, 0, 0};
    };
    auto array = [&](Address base, Address keys) {
        auto d = image(base, 256, 256, 34, 0xd1b003ac);
        d[4] = 5;
        d[5] |= 8u << 4;
        d[6] = 0x6b0000 | (Word(keys >> 8) << 24);
        d[7] = Word(keys >> 16);
        return d;
    };
    auto single = [](const Image& d, Address base, std::size_t bytes) {
        const auto view = indexed_copy_destination(d);
        check(view && view->color.address == base && view->color.bytes == bytes &&
              !view->keys.address && !view->keys.bytes);
    };
    auto invalid = [](const Image& d) { check(!indexed_copy_destination(d)); };
    auto flip = [&](Image d, unsigned i, Word bits) {
        d[i] ^= bits;
        invalid(d);
    };
    constexpr Address end = Address{1} << 48;
    const auto rg = image(color, 128, 128, 27, 0x91b0022c);
    const auto r8 = image(color, 512, 512, 5, 0x90000204);
    const auto dense_rg = image(color, 128, 128, 27, 0x9000022c);
    single(dense_rg, color, 65536);
    auto no_hint = dense_rg;
    no_hint[5] = 0;
    single(no_hint, color, 65536);
    single(image(end-256,64,1,27,0x9000022c),end-256,256);
    invalid(image(end-256,64,2,27,0x9000022c));
    invalid(image(color,127,128,27,0x9000022c));
    invalid(image(color,128,128,29,0x9000022c));
    single(rg, color, 65536);
    single(image(color, 129, 129, 27, 0x91b0022c), color, 4 * 65536);
    single(r8, color, 512 * 512);
    single(image(end-256, 256, 1, 5, 0x90000204), end-256, 256);
    invalid(image(end-256, 256, 2, 5, 0x90000204));
    invalid(image(color, 255, 512, 5, 0x90000204));
    invalid(image(0, 256, 1, 5, 0x90000204));
    invalid(image(color, 128, 128, 29, 0x91b0022c));
    invalid(image(end-65536, 129, 1, 27, 0x91b0022c));
    flip(rg, 0, 1);
    for (const auto& d : {rg, r8, dense_rg}) {
        flip(d, 1, 1u << 8);
        flip(d, 2, 1u << 12);
        for (unsigned i : {3u,4u,5u,6u,7u}) flip(d, i, 1);
    }

    const auto packed = array(color, metadata);
    const auto view = indexed_copy_destination(packed);
    check(view && view->color.address == color && view->color.bytes == 0x240000 &&
          view->keys.address == metadata && view->keys.bytes == 0x2400);
    check(indexed_copy_destination(array(end-0x240000, metadata)).has_value());
    check(indexed_copy_destination(array(color, color+0x240000)).has_value());
    invalid(array(end-0x230000, metadata));
    invalid(array(color, end-0x2000));
    invalid(array(color, 0));
    invalid(array(color, metadata+256));
    invalid(array(color, color-0x2000));
    invalid(array(color, color+0x230000));
    flip(packed, 0, 1);
    flip(packed, 1, 1u << 20);
    flip(packed, 1, 1u << 30);
    flip(packed, 2, 1u << 14);
    flip(packed, 3, 1u << 30);
    flip(packed, 4, 1);
    flip(packed, 4, 1u << 16);
    flip(packed, 5, 1u << 4);
    flip(packed, 6, 1u << 21);
}

void linear() {
    std::array<Word,8> image{Word(color >> 8), Word(color >> 40) | 0xc3800000,
                             0x3fc03f, 0xd0000f2e, 0, 0x700000, 0, 0};
    constexpr Word slot = 2, stride = 0xf * slot;
    std::map<Word, Word> cx{
        {0x318 + stride, Word(color >> 8)}, {0x390 + slot, Word(color >> 40)},
        {0x31b + stride, 0}, {0x31c + stride, 0x8828}, {0x31d + stride, 0},
        {0x31e + stride, 0x48}, {0x3b0 + slot, 0x3fc0ff}, {0x3b8 + slot, 0x4dc00000}
    };
    auto get = [&](Word reg) -> std::optional<Word> {
        if (auto it = cx.find(reg); it != cx.end()) return it->second;
        return {};
    };
    auto target = [&] { return linear_bgra_target_from_cx(get, slot); };
    const auto surface = linear_bgra_image(image);
    check(surface == LinearColor{color, 256, 256, 256 * 256 * 4} && target() == surface);
    cx[0x3b0 + slot] = (127u << 14) | 255;
    check(target() != surface);
    image[2] = (255u << 14) | 31;
    check(target() == linear_bgra_image(image) && target().width == 128);
    ++cx[0x318 + stride];
    check(target() != linear_bgra_image(image));
    --cx[0x318 + stride];
    for (Word reg : {0x31b + stride, 0x31c + stride, 0x31d + stride,
                     0x31e + stride, 0x3b8 + slot}) {
        cx[reg] ^= 1;
        reject("unsupported_linear_bgra_target", target);
        cx[reg] ^= 1;
    }
    cx[0x3b0 + slot] ^= 1u << 14;
    reject("invalid_linear_bgra_extent", target);
    cx[0x3b0 + slot] |= 1u << 28;
    reject("unsupported_linear_bgra_target", target);
    cx.erase(0x390 + slot);
    reject("missing_linear_bgra_register", target);
    reject("unsupported_linear_bgra_target", [&] { linear_bgra_target_from_cx(get, 8); });
    for (unsigned i : {3u, 4u, 5u, 6u, 7u}) {
        auto bad = image;
        bad[i] ^= 1;
        reject("unsupported_linear_bgra_image", [&] { linear_bgra_image(bad); });
    }
    image[1] ^= 1u << 30;
    reject("invalid_linear_bgra_extent", [&] { linear_bgra_image(image); });
    image[0] = 0xffffffff;
    image[1] = 0xc38000ff;
    reject("invalid_linear_bgra_extent", [&] { linear_bgra_image(image); });
}

auto descriptor(Word width, Word height, Address keys) {
    return std::array<Word,8>{
        Word(color >> 8), Word(color >> 40) | (50u << 20) | ((width-1) << 30),
        ((width-1) >> 2) | ((height-1) << 14), 0x91b00fac, 0, 0x700000,
        0x6b0000 | (Word(keys >> 8) << 24), Word(keys >> 16)
    };
}

void sampling() {
    const auto layout = dcc_sampled_layout(descriptor(513, 128, metadata));
    check(layout.address == color && layout.key_address == metadata && !layout.render_target);
    check(layout.width == 513 && layout.height == 128 && layout.bytes == 5 * 65536 &&
          layout.key_bytes == 2 * 4096);
    check(dcc_sampled_layout(descriptor(1, 1, metadata)).key_bytes == 4096);
    check(dcc_sampled_layout(descriptor(512, 512, metadata)).key_bytes == 4096);
    check(dcc_sampled_layout(descriptor(513, 1025, metadata)).key_bytes == 6 * 4096);
    std::vector<uint8_t> keys(layout.key_bytes, 0xff);
    const Snapshot view{metadata, keys};
    check(!dcc_clear_texel(layout, view));
    constexpr std::array<Word,4> expected{0, 0xc0000000, 0x3fffffff, UINT32_MAX};
    for (unsigned i = 0; i < expected.size(); ++i) {
        std::ranges::fill(keys, uint8_t(i << 6));
        check(dcc_clear_texel(layout, view) == expected[i]);
    }
    keys.back() = 0xff;
    reject("mixed_dcc_keys", [&] { dcc_clear_texel(layout, view); });
    for (uint8_t value : {0x20, 0x10, 0x41, 0xfe}) {
        std::ranges::fill(keys, value);
        reject("unsupported_dcc_key", [&] { dcc_clear_texel(layout, view); });
    }
    reject("invalid_dcc_snapshot", [&] { dcc_clear_texel(layout, {metadata+256, keys}); });
    reject("invalid_dcc_snapshot", [&] { dcc_clear_texel(layout, {metadata, view.data.first(4096)}); });
    reject("invalid_dcc_snapshot", [&] { dcc_clear_texel(layout, {metadata, {}}); });
    reject("invalid_dcc_snapshot", [&] {
        dcc_clear_texel(dcc_sampled_layout(descriptor(128, 128, metadata)), view);
    });
    reject("invalid_dcc_range", [&] { dcc_sampled_layout(descriptor(256, 256, color + 65536)); });
    reject("invalid_dcc_range", [&] { dcc_sampled_layout(descriptor(513, 128, color - 4096)); });
    constexpr Address end = Address{1} << 48;
    check(dcc_sampled_layout(descriptor(128, 128, end - 4096)).key_address == end - 4096);
    reject("buffer_overflow", [&] { dcc_sampled_layout(descriptor(513, 128, end - 4096)); });
    const std::vector<uint8_t> data(layout.bytes);
    reject("invalid_dcc_output", [&] { dcc_output_keys(layout, {color, data}); });
}

void rgba16_capture() {
    constexpr Word width = 132, height = 67, depth = 5;
    constexpr size_t slice = 2 * 2 * 65536; // 128 by 64 texels per thin block
    constexpr Address end = Address{1} << 48;
    auto image = [](Address base, Address keys) {
        auto d = descriptor(width, height, keys);
        d[0] = Word(base >> 8);
        d[1] = Word(base >> 40) | (71u << 20) | ((width - 1) << 30);
        d[3] = 0xa1b00fac;
        d[4] = depth - 1;
        return d;
    };
    auto verify = [](DccCaptureRanges r, size_t bytes) {
        check(r.address == color && r.bytes == bytes &&
              r.key_address == metadata && r.key_bytes == bytes / 256);
    };
    auto d = image(color,metadata);
    verify(rgba16_dcc_sample_ranges(d), slice * depth);
    d[3] = 0x91b00fac;
    reject("unsupported_rgba16_sample", [&] { rgba16_dcc_sample_ranges(d); });
    d[4] = 0;
    verify(rgba16_dcc_sample_ranges(d), slice);
    d = image(color,metadata);
    for (auto [i,bits] : std::map<Word,Word>{{1,1u<<20},{2,1u<<12},{3,1},{4,1u<<16},{5,1},{6,1u<<21}}) {
        d[i] ^= bits;
        reject("unsupported_rgba16_sample", [&] { rgba16_dcc_sample_ranges(d); });
        d[i] ^= bits;
    }
    // A valid first slice does not prove the remaining slices or their keys.
    reject("invalid_dcc_range", [&] { rgba16_dcc_sample_ranges(image(color,color+slice)); });
    reject("buffer_overflow", [&] { rgba16_dcc_sample_ranges(image(end-slice,metadata)); });
    reject("buffer_overflow", [&] { rgba16_dcc_sample_ranges(image(color,end-4096)); });

    constexpr Word slot = 3, stride = slot * 15;
    std::map<Word,Word> cx{
        {0x318+stride, Word(color >> 8)}, {0x390+slot, Word(color >> 40)},
        {0x31b+stride, (depth-1)<<13}, {0x31c+stride, 0x10040730}, {0x31d+stride, 0},
        {0x31e + stride, 0x180028}, {0x3b0+slot, ((width-1)<<14) | (height-1)},
        {0x3b8+slot, 0x4ec6c000 | (depth-1)}, {0x325+stride, Word(metadata >> 8)},
        {0x3a8+slot, Word(metadata >> 40)}
    };
    auto get = [&](Word reg) -> std::optional<Word> {
        if (auto it = cx.find(reg); it != cx.end()) return it->second;
        return {};
    };
    auto target = [&] { return rgba16_dcc_volume_ranges(get,slot); };
    verify(target(), slice * depth);
    cx[0x31b+stride] = depth << 13; // end clamped to actual volume depth
    verify(target(), slice * depth);
    for (Word view : {(depth-2)<<13, (depth<<13)|1, (depth<<13)|(1u<<26), (depth<<13)|(1u<<31)}) {
        cx[0x31b+stride] = view;
        reject("unsupported_rgba16_volume", target);
    }
    cx[0x31b+stride] = (depth-1)<<13;
    cx[0x3b0+slot] |= 1u << 28;
    reject("unsupported_rgba16_volume", target);
    cx[0x3b0+slot] ^= 1u << 28;
    cx[0x325+stride] = Word((color+slice) >> 8);
    cx[0x3a8+slot] = Word(color >> 40);
    reject("invalid_dcc_range", target);
}

void materialization() {
    const auto layout = dcc_sampled_layout(descriptor(129, 128, metadata));
    check(layout.bytes == 2 * 65536 && layout.key_bytes == 4096);
    std::vector<uint8_t> keys(layout.key_bytes, 0x10), bytes(layout.bytes, 0xad);
    for (std::size_t i = 0; i < bytes.size(); i += 256) {
        bytes[i] = uint8_t(i >> 8);
        bytes[i+1] = uint8_t(i >> 16);
        bytes[i+2] = 0x45;
        bytes[i+3] = 0xf8;
    }
    const auto original = bytes;
    const Snapshot plane{metadata, keys}, backing{color, bytes};
    const auto expand = [&] { return dcc_materialize_color(layout, plane, backing); };
    const auto expanded = expand();
    check(expanded.size() == bytes.size() && original == bytes);
    for (std::size_t i = 0; i < expanded.size(); ++i)
        check(expanded[i] == original[(i / 256) * 256 + i % 4]);
    reject("invalid_dcc_color", [&] { dcc_materialize_color(layout, plane, {color+256, bytes}); });
    reject("invalid_dcc_color", [&] {
        dcc_materialize_color(layout, plane, {color, backing.data.first(layout.bytes-4)});
    });
    reject("invalid_dcc_snapshot", [&] {
        dcc_materialize_color(layout, {metadata, plane.data.first(layout.bytes/256)}, backing);
    });
    keys.back() = 0xff;
    reject("mixed_dcc_keys", expand);
    std::ranges::fill(keys, 0x20);
    reject("unsupported_dcc_key", expand);
    std::ranges::fill(keys, 0xff);
    check(expand() == original);
    std::ranges::fill(keys, 0x40);
    const auto constant = expand();
    for (std::size_t i = 0; i < constant.size(); ++i)
        check(constant[i] == (i % 4 == 3 ? 0xc0 : 0));
}

void r8_pixels() {
    constexpr Word w=259, h=257;
    const std::array<Word,8> image{Word(color>>8), Word(color>>40) | (1u<<20) | ((w-1)<<30),
        ((w-1)>>2) | ((h-1)<<14),0x91b00204,0,0x700000,
        0x2b0000 | (Word(metadata>>8)<<24),Word(metadata>>16)};
    std::map<Word,Word> cx{
        {0x318,Word(color>>8)}, {0x390,Word(color>>40)}, {0x31b,0}, {0x31c,0x10008004},
        {0x31d,0}, {0x31e,0x180028}, {0x3b0,((w-1)<<14)|(h-1)}, {0x3b8,0x4dc6c000},
        {0x325,Word(metadata>>8)}, {0x3a8,Word(metadata>>40)}
    };
    const auto get = [&](Word reg) -> std::optional<Word> {
        if (auto it = cx.find(reg); it != cx.end()) return it->second;
        return {};
    };
    const auto dst = indexed_r8_dcc_target(get);
    const auto src = indexed_r8_dcc_sampled(image);
    check(dst.bytes == 4*65536 && dst.key_bytes == 1024 && dst.target && !src.target);
    check(src.width == w && src.height == h && src.bytes == dst.bytes && src.key_bytes == dst.key_bytes);
    std::vector<uint8_t> raw(dst.bytes), keys(dst.key_bytes,0xff);
    for (size_t i=0; i<raw.size(); ++i) raw[i]=uint8_t(i+(i>>8));
    const std::array<Snapshot,2> memory{{{color,raw},{metadata,keys}}};
    const auto initial = src.read(memory);
    std::vector<bool> seen(raw.size());
    for (Word y=0; y<h; ++y) for (Word x=0; x<w; ++x) {
        const auto pos = dst.offset(x,y);
        check(pos < raw.size() && !seen[pos] && initial.linear[y*w+x] == raw[pos]);
        seen[pos] = true;
    }
    reject("invalid_r8_dcc_coordinates",[&]{ dst.offset(w,0); });
    for (auto key : {0,0x40,0x80,0xc0}) {
        std::ranges::fill(keys,key);
        for (const auto& pixels : {src.read(memory),dst.read(memory)}) {
            const uint8_t value = key & 0x80 ? 255 : 0;
            check(pixels.linear == std::vector<uint8_t>(w*h,value));
            check(pixels.native == std::vector<uint8_t>(raw.size(),value));
        }
    }
    std::ranges::fill(keys,0x20);
    reject("missing_dcc_clear_word",[&]{ src.read(memory); });
    reject("missing_dcc_clear_word",[&]{ dst.read(memory); });
    cx[0x323] = 0x87654321;
    check(indexed_r8_dcc_target(get).read(memory).native == std::vector<uint8_t>(raw.size(),0x21));
    std::ranges::fill(keys,0x42);
    reject("unsupported_dcc_key",[&]{ dst.read(memory); });
    keys.back() = 0xff;
    reject("mixed_dcc_keys",[&]{ src.read(memory); });
    std::ranges::fill(keys,0x10);
    auto pixels = dst.read(memory);
    check(pixels.native == raw && pixels.linear == src.read(memory).linear);
    for (Word y=0; y<h; ++y) for (Word x=0; x<w; ++x)
        check(pixels.linear[y*w+x] == raw[dst.offset(x,y)&~size_t{255}]);
    pixels.linear.back() ^= 0x7f;
    const auto writes = dst.writeback(pixels.native,pixels.linear);
    check(writes.size()==2 && writes[0].address == color && writes[1].address == metadata);
    check(writes[1].bytes == std::vector<uint8_t>(keys.size(),0xff));
    for (size_t i=0; i<raw.size(); ++i)
        if (!seen[i]) check(writes[0].bytes[i] == raw[i]);
    const std::array<Snapshot,2> after{{{color,writes[0].bytes},{metadata,writes[1].bytes}}};
    check(src.read(after).linear == pixels.linear);
    reject("missing_range",[&]{ dst.read(std::span(memory).first(1)); });
    reject("invalid_r8_dcc_output",[&]{ src.writeback(pixels.native,pixels.linear); });
    reject("invalid_r8_dcc_output",[&]{ dst.writeback(pixels.native,std::span(pixels.linear).subspan(1)); });
    reject("invalid_r8_dcc_output",[&]{ dst.writeback(std::span(pixels.native).subspan(1),pixels.linear); });
    cx[0x31c] = 0x10008014;
    reject("unsupported_r8_dcc_target",[&]{ indexed_r8_dcc_target(get); });
}

void packed_volume() {
    constexpr Word slot=1, stride=15;
    std::map<Word,Word> cx{
        {0x318+stride,Word(color>>8)}, {0x390+slot,Word(color>>40)},
        {0x31b+stride,32u<<13}, {0x31c+stride,0x10008024}, {0x31d+stride,0},
        {0x31e + stride,0x180028}, {0x3b0+slot,(31u<<14)|31},
        {0x3b8+slot,0x4ec6c01f}, {0x325+stride,Word(metadata>>8)}, {0x3a8+slot,Word(metadata>>40)}
    };
    const auto get = [&](Word reg) -> std::optional<Word> {
        if (auto it = cx.find(reg); it != cx.end()) return it->second;
        return {};
    };
    const std::array<Word,8> d{Word(color>>8), Word(color>>40) | (50u<<20) | (3u<<30),
        7u | (31u<<14),0xa1b00fac,31,0x700000,0x6b0000 | (Word(metadata>>8)<<24),Word(metadata>>16)};
    auto target = [&] { return indexed_packed_volume_target(get,slot); };
    const auto v = indexed_packed_volume(d);
    const auto t = target();
    for (auto layout : {v,t}) {
        check(layout.slice.width==32 && layout.slice.height==32 && layout.depth==32);
        check(layout.ranges.address==color && layout.ranges.bytes==32*65536 &&
              layout.ranges.key_address==metadata && layout.ranges.key_bytes==8192);
    }
    check(v.offset(0,0,1)==65536+2048 && v.offset(0,0,16)==16*65536);
    reject("invalid_packed_volume_coordinates",[&]{ v.offset(0,0,32); });
    reject("unsupported_packed_dcc_image",[&]{ dcc_sampled_layout(d); });
    reject("unsupported_packed_dcc_target",[&]{ dcc_target_layout_from_cx(get,slot); });
    for (auto [index,mask] : std::array<std::pair<int,Word>,6>{{
             {1,1u<<20},{2,1u<<12},{3,1u<<12},{4,1u<<13},{5,16},{6,1u<<22}}}) {
        auto bad=d;
        bad[index] ^= mask;
        reject("unsupported_packed_volume",[&]{ indexed_packed_volume(bad); });
    }
    cx[0x31b+stride] = 31u<<13;
    check(target().ranges.bytes==v.ranges.bytes);
    for (Word view : {30u<<13,(31u<<13)|1,(31u<<13)|(1u<<26)}) {
        cx[0x31b+stride]=view;
        reject("unsupported_packed_volume",target);
    }
    cx[0x31b+stride]=32u<<13;
    cx[0x325+stride]=Word((color+65536)>>8);
    cx[0x3a8+slot]=Word(color>>40);
    reject("invalid_dcc_range",target);
    cx.erase(0x390+slot);
    reject("missing_dcc_register",target);
}

void target() {
    constexpr Word slot = 2, stride = 15 * slot;
    std::map<Word,Word> cx{
        {0x318+stride, Word(color >> 8)}, {0x390+slot, Word(color >> 40)},
        {0x31b+stride, 0}, {0x31c+stride, 0x10008024}, {0x31d+stride, 0},
        {0x31e + stride, 0x180028}, {0x3b0+slot, (127u << 14) | 255u},
        {0x3b8+slot, 0x4dc6c000}, {0x325+stride, Word(metadata >> 8)},
        {0x3a8+slot, Word(metadata >> 40)}
    };
    const auto get = [&](Word reg) -> std::optional<Word> {
        if (auto it = cx.find(reg); it != cx.end()) return it->second;
        return {};
    };
    cx[0x31c+stride] = 0x10008004;
    const auto r8 = [&](Word width, Word height, std::size_t tiles) {
        cx[0x3b0+slot] = ((width-1)<<14) | (height-1);
        const std::array<Word,8> image{Word(color>>8), Word(color>>40) | (1u<<20) | ((width-1)<<30),
            ((width-1)>>2) | ((height-1)<<14),0x91b00204,0,0x700000,
            0x2b0000 | (Word(metadata>>8)<<24),Word(metadata>>16)};
        for (auto r : {dcc_capture_ranges(get,slot),r8_dcc_sample_ranges(image)})
            check(r.address == color && r.key_address == metadata &&
                  r.bytes == tiles*65536 && r.key_bytes == tiles*256);
        return image;
    };
    r8(256,256,1);
    r8(257,255,2);
    r8(257,257,4);
    const auto image = r8(3840,2160,135);
    for (auto [index,mask] : std::array<std::pair<int,Word>,6>{{
             {1,4u<<20},{2,1u<<12},{3,1u<<12},{4,1},{5,16},{6,1u<<22}}}) {
        auto bad = image;
        bad[index] ^= mask;
        reject("unsupported_r8_dcc_sample",[&]{ r8_dcc_sample_ranges(bad); });
    }
    auto alias = image;
    alias[6] = 0x2b0000 | (Word(color>>8)<<24);
    alias[7] = Word(color>>16);
    reject("invalid_dcc_range",[&]{ r8_dcc_sample_ranges(alias); });
    reject("invalid_dcc_range",[&]{ r8_dcc_planes(color+256,metadata,1,1); });
    reject("buffer_overflow",[&]{ r8_dcc_planes((Address{1}<<48)-65536,metadata,257,1); });
    reject("buffer_overflow",[&]{ r8_dcc_planes(color,(Address{1}<<48)-256,257,1); });
    reject("unsupported_packed_dcc_target",[&]{ dcc_target_layout_from_cx(get,slot); });
    cx[0x3b0+slot] |= 1u<<28;
    reject("unsupported_dcc_capture",[&]{ dcc_capture_ranges(get,slot); });
    cx[0x3b0+slot] = (127u<<14) | 255u;
    for (Word info : {0x10040730u,0x10008828u,0x10008e28u,0x10008014u}) {
        cx[0x31c+stride] = info;
        const auto ranges = dcc_capture_ranges(get, slot);
        const bool wide = info == 0x10040730;
        check(ranges.address == color && ranges.key_address == metadata &&
              ranges.bytes == (wide ? 262144 : 131072) && ranges.key_bytes == (wide ? 1024 : 4096));
        reject("unsupported_packed_dcc_target", [&] { dcc_target_layout_from_cx(get, slot); });
    }
    cx[0x31c+stride] = 0x10040718;
    // A single-level 32-bit R_X surface has one key page per
    // 512 x 512 metadata block. The sample and target must agree.
    for (auto [w,h,tiles,pages] : std::array<std::array<Word,4>,4>{{
            {3840,2160,510,40},{1920,1080,135,12},{240,135,4,1},{60,34,1,1}}}) {
        cx[0x3b0+slot] = ((w-1)<<14) | (h-1);
        const auto target = indexed_rgb11_target_ranges(get,slot);
        std::array<Word,8> d{Word(color>>8),Word(color>>40)|0xc2400000,
            ((h-1)<<14)|((w-1)>>2),0x91b003ac,0,0x700000,Word((metadata>>8)<<24)|0x6b0000,Word(metadata>>16)};
        const auto sample = indexed_float_sample_ranges(d);
        for (auto p : {target,sample})
            check(p.address==color && p.bytes==65536*tiles && p.key_address==metadata && p.key_bytes==4096*pages);
        d[5]=0x700080;
        reject("unsupported_indexed_float_sample",[&]{ indexed_float_sample_ranges(d); });
        d[5]=0x700000;
        d[6]=0x6b0000;
        d[7]=Word(color>>16);
        reject("invalid_dcc_range",[&]{ indexed_float_sample_ranges(d); });
    }
    std::array<Word,8> half{Word(color>>8),Word(color>>40)|0xc4700000,0x21bc3bf,0x90900fac,0,0x700000,0,0};
    auto thin = half;
    thin[1] = Word(color>>40) | 0xc2400000;
    thin[3] = 0x909003ac;
    const auto packed_thin = indexed_float_sample_ranges(thin);
    check(packed_thin.address==color && packed_thin.bytes==510*65536 && !packed_thin.key_bytes);
    thin[7] = 1;
    reject("unsupported_indexed_float_sample",[&]{ indexed_float_sample_ranges(thin); });
    const auto rgba = indexed_float_sample_ranges(half);
    std::vector<uint8_t> tiled(4*65536);
    tiled[8]=1; tiled[16]=2; tiled[65536]=3; tiled[2*65536]=4; tiled[3*65536+7]=5;
    const auto linear = indexed_half4_linear(129,65,tiled);
    check(linear[8]==1 && linear[129*8]==2 && linear[128*8]==3 &&
          linear[64*129*8]==4 && linear.back()==5);
    tiled.pop_back();
    reject("invalid_indexed_half4_layout",[&]{ indexed_half4_linear(129,65,tiled); });
    check(rgba.address==color && rgba.bytes==1020*65536 && !rgba.key_address && !rgba.key_bytes);
    for (auto i : {1,2,3,4,5,6,7}) {
        auto invalid=half;
        invalid[i] ^= i==1 ? 1u<<20 : i==2 ? 1u<<12 : 1u;
        reject("unsupported_indexed_float_sample",[&]{ indexed_float_sample_ranges(invalid); });
    }
    cx[0x3b0+slot] = (8u<<28) | (255u<<14) | 255u;
    reject("unsupported_dcc_capture",[&]{ indexed_rgb11_target_ranges(get,slot); });
    const auto packed = dcc_capture_ranges(get,slot);
    reject("unsupported_packed_dcc_target", [&] { dcc_target_layout_from_cx(get,slot); });
    reject("unsupported_rgba16_dcc_target", [&] { rgba16_dcc_target_from_cx(get,slot); });
    check(packed.address == color && packed.bytes == 6*65536 &&
          packed.key_address == metadata && packed.key_bytes == 1536);
    for (Word bit : {1u,1u<<14,1u<<28}) {
        cx[0x3b0+slot] ^= bit;
        reject("unsupported_dcc_capture", [&] { dcc_capture_ranges(get,slot); });
        cx[0x3b0+slot] ^= bit;
    }
    cx[0x3b0+slot] = (127u<<14) | 255u;
    cx[0x31c+stride] = 0x10008828;
    cx.erase(0x3a8+slot);
    reject("missing_dcc_register", [&] { dcc_capture_ranges(get, slot); });
    cx[0x3a8+slot] = Word(color >> 40);
    cx[0x325+stride] = Word(color >> 8);
    reject("invalid_dcc_range", [&] { dcc_capture_ranges(get, slot); });
    cx[0x3a8+slot] = Word(metadata >> 40);
    cx[0x325+stride] = Word(metadata >> 8);
    cx[0x31c+stride] = 0x10008024;
    const auto layout = dcc_target_layout_from_cx(get, slot);
    check(layout.address == color && layout.key_address == metadata && layout.render_target &&
          layout.width == 128 && layout.height == 256 && layout.bytes == 131072 && layout.key_bytes == 4096);
    const std::vector<uint8_t> pixels(layout.bytes, 0xa5);
    const auto keys = dcc_output_keys(layout, {color, pixels});
    check(keys == std::vector<uint8_t>(4096, 0xff));
    check(!dcc_clear_texel(dcc_sampled_layout(descriptor(128, 256, metadata)), {metadata, keys}));
    reject("invalid_dcc_output", [&] { dcc_output_keys(layout, {color, std::span(pixels).first(65536)}); });
    reject("invalid_dcc_output", [&] { dcc_output_keys(layout, {color+65536, pixels}); });
    reject("invalid_dcc_slot", [&] { dcc_target_layout_from_cx(get, 8); });

    // Resolve the same slot from an immutable register snapshot and ensure
    // malformed metadata is reported against the draw, not the table.
    auto indexed = [&] {
        std::vector<uint8_t> bytes;
        for (const auto& [reg,value] : cx) {
            for (Word word : {reg,value}) for (unsigned i = 0; i < 4; ++i)
                bytes.push_back(uint8_t(word >> (8*i)));
        }
        const std::array resources{Snapshot{0x20000, bytes}};
        const std::array<Word,20> commands{
            0xc0039f00, 0x20000, 0, 0x80000000, Word(cx.size()),
            0xc0002f00, 1, 0xc0012600, 0x30000, 0, 0xc0001300, 6,
            0xc0017a00, 0x20000243, 0x400, 0xc0033500, 6, 0, 6, 0
        };
        const auto queue = CommandReducer{}.reduce_indexed({commands, resources}, 0x10000);
        return std::get<IndexedDrawStep>(queue.steps.at(0));
    };
    const auto valid = indexed();
    check(dcc_target_layout(valid, slot).key_address == metadata);
    cx[0x3a8+slot] = 256;
    reject("invalid_dcc_address", [&] { dcc_target_layout_from_cx(get, slot); });
    cx.erase(0x3a8+slot);
    const auto missing = indexed();
    reject("invalid_dcc_address", [&] {
        try { dcc_target_layout(missing, slot); }
        catch (const Error& e) { check(e.offset == 15); throw; }
    });
    cx[0x3a8+slot] = cx[0x325+stride] = 0;
    reject("invalid_dcc_range", [&] { dcc_target_layout_from_cx(get, slot); });
}
}

int main() {
    copy_destinations();
    linear();
    sampling();
    rgba16_capture();
    materialization();
    packed_volume();
    r8_pixels();
    target();
}
