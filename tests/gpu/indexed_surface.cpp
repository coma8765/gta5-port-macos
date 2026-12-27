#include "gpu/indexed_surface.hpp"

#include <stdexcept>
#include <string_view>
#include <tuple>

using namespace ps5::gpu;
namespace {
void check(bool condition) {
    if (!condition) throw std::runtime_error("indexed surface mismatch");
}
void reject(std::string_view reason, auto&& operation) {
    try { operation(); }
    catch (const Error& e) { check(reason == e.reason); return; }
    throw std::runtime_error("invalid indexed surface accepted");
}

constexpr Address source = 0x1200010000, dest = 0x2400100000, keys = 0x3200200000;
using Image = std::array<Word,8>;
Image image(Address base, Word w, Word h, Address meta = 0) {
    return {Word(base >> 8), Word(base >> 40) | ((meta ? 50u : 56u) << 20) | ((w-1) << 30),
            ((w-1) >> 2) | ((h-1) << 14), meta ? 0x91b00facu : 0x90900f2eu, 0, 0x700000,
            meta ? 0x6b0000u | (Word(meta >> 8) << 24) : 0u, Word(meta >> 16)};
}
IndexedDrawStep draw(Image texture, Word width, Word height, bool packed,
                     Word tiled_info = 0, Address mask = keys, std::optional<Word> clear = 0,
                     Word linear_info = 0x8828, Word last_mip = 0, Word slot = 0) {
    std::array<Word,28> cx{
        0x318, Word(dest >> 8), 0x390, Word(dest >> 40), 0x31b, 0,
        0x31c, tiled_info ? tiled_info : (packed ? 0x10008024u : linear_info),
        0x31d, 0, 0x31e, packed ? 0x180028u : 0x48u,
        0x3b0, (last_mip << 28) | ((width-1) << 14) | (height-1),
        0x3b8, packed || tiled_info ? 0x4dc6c000u : 0x4dc00000u,
        0x325, Word(keys >> 8), 0x3a8, Word(keys >> 40),
        0x31f, Word(mask >> 8), 0x398, Word(mask >> 40), clear ? 0x323u : 0x322u, clear.value_or(0), 0x324, 0
    };
    for (size_t i = 0; i < cx.size(); i += 2) cx[i] += cx[i] >= 0x390 ? slot : 15*slot;
    const std::array snapshots{Snapshot{0x20000, {reinterpret_cast<const uint8_t*>(cx.data()), sizeof(cx)}}};
    std::vector<Word> commands{0xc0039f00, 0x20000, 0, 0x80000000, cx.size()/2, 0xc0097600, 0xb, 16};
    commands.insert(commands.end(), texture.begin(), texture.end());
    commands.insert(commands.end(), {0xc0002f00, 1, 0xc0012600, 0x30000, 0, 0xc0001300, 6,
        0xc0017a00, 0x20000243, 0x400, 0xc0033500, 6, 0, 6, 0});
    const auto queue = CommandReducer{}.reduce_indexed({commands, snapshots}, 0x10000);
    return std::get<IndexedDrawStep>(queue.steps.at(0));
}

void unorm_dcc_targets() {
    constexpr Word width = 129, height = 2, clear = 0xc7531409;
    std::vector<uint8_t> color(2*65536,0xad), meta(4096);
    color[0] = 3;
    color[4] = 11;
    color[256] = 17;
    color[65536] = 23;
    const std::array memory{Snapshot{dest,color},Snapshot{keys,meta}};
    using F = IndexedSurfaceFormat;
    for (auto [info,format,slot] : {std::tuple{0x10008014u,F::rg16_unorm,1u},
                                   std::tuple{0x10008828u,F::bgra8_unorm,2u},
                                   std::tuple{0x10008e28u,F::bgra8_srgb,7u}}) {
        const auto step = draw({},width,height,true,info,keys,clear,0,0,slot);
        auto load = [&] { return indexed_target(step,memory,slot); };
        for (Word key : {0u,0x40u,0x80u,0xc0u,0x20u,0x10u,0xffu}) {
            std::ranges::fill(meta,uint8_t(key));
            const auto view = load();
            check(view.target && view.format == format && view.pixel_bytes() == 4 &&
                  view.linear.size() == width*height*4 && view.bytes == color.size() &&
                  view.key_bytes == meta.size());
            auto expected = color;
            if (key == 0x10 || key == 0xff) {
                check(view.linear[0] == 3 && view.linear[4] == (key == 0x10 ? 3 : 11) &&
                      view.linear[8*4] == 17 && view.linear[128*4] == 23);
                if (key == 0x10) {
                    for (Word y=0; y<height; ++y)
                        for (Word x=0; x<width; ++x) {
                            const auto off = guest_surface_offset(rgba_tiles(dest,width,height),x,y);
                            std::memcpy(expected.data()+off,color.data()+(off & ~size_t{255}),4);
                        }
                }
            } else {
                const uint8_t low = key & 0x80 ? 255 : 0;
                const uint8_t high = key & 0x40 ? 255 : 0;
                const std::array<uint8_t,4> pixel = key == 0x20 ?
                    std::array<uint8_t,4>{9,20,83,199} :
                    std::array<uint8_t,4>{low,low,format == F::rg16_unorm ? high : low,high};
                for (size_t i=0; i<expected.size(); i+=4)
                    std::memcpy(expected.data()+i,pixel.data(),4);
                check(std::ranges::equal(view.linear,std::span(expected).first(view.linear.size())));
            }
            auto rendered = view.linear;
            rendered[128*4+2] = 0x52;
            expected[65536+2] = 0x52;
            const auto writes = indexed_writeback(view,rendered);
            check(writes.size() == 2 && writes[0].address == dest && writes[0].bytes == expected &&
                  writes[1].address == keys && writes[1].bytes == std::vector<uint8_t>(4096,0xff));
            const std::array after{Snapshot{dest,writes[0].bytes},Snapshot{keys,writes[1].bytes}};
            check(indexed_target(step,after,slot).linear == rendered &&
                  color[65536+2] == 0xad && meta.front() == key);
        }
        meta.back() = 0;
        reject("mixed_dcc_keys",load);
        std::ranges::fill(meta,0x11);
        reject("unsupported_dcc_key",load);
        std::ranges::fill(meta,0x20);
        reject("missing_dcc_clear_word",[&] {
            indexed_target(draw({},width,height,true,info,keys,std::nullopt,0,0,slot),memory,slot);
        });
        reject("missing_range",[&] { indexed_target(step,std::span(memory).first(1),slot); });
        reject("unsupported_dcc_capture",[&] {
            indexed_target(draw({},width,height,true,info,keys,clear,0,1,slot),memory,slot);
        });
    }
}

void standard_to_linear() {
    auto desc = image(source, 256, 256);
    const auto step = draw(desc, 256, 256, false);
    std::vector<uint8_t> src(4 * 65536), dst(src.size(), 0x7f);
    for (std::size_t p = 0; p < src.size(); p += 4) {
        src[p] = uint8_t(p >> 2);
        src[p+1] = uint8_t(p >> 10);
        src[p+2] = 0x71;
        src[p+3] = 0x93;
    }
    const std::array memory{Snapshot{source, src}, Snapshot{dest, dst}};
    const auto target = indexed_target(step, memory);
    const auto texture = indexed_texture(step, memory);
    check(target.linear == dst && !target.key_bytes && target.format == IndexedSurfaceFormat::bgra8_unorm);
    check(!target.arrayed && !texture.arrayed && target.pixel_bytes() == 4 && texture.pixel_bytes() == 4);
    check(!indexed_surfaces_overlap(texture, target) && texture.linear.size() == src.size());
    check(texture.width == 256 && texture.height == 256 && texture.address == source);
    auto point = [&](Word x, Word y, std::size_t offset) {
        check(std::memcmp(texture.linear.data() + (y*256+x)*4, src.data() + offset, 4) == 0);
    };
    // Independent bit positions from TextureDetile.comp, including both block axes.
    point(1,0,4); point(2,0,8); point(4,0,128); point(8,0,512);
    point(16,0,2048); point(32,0,8192); point(64,0,32768);
    point(0,1,16); point(0,2,32); point(0,4,64); point(0,8,256);
    point(0,16,1024); point(0,32,4096); point(0,64,16384);
    point(127,127,65532); point(128,0,65536); point(0,128,131072); point(255,255,262140);
    const auto writes = indexed_writeback(target, texture.linear);
    check(writes.size() == 1 && writes[0].address == dest && writes[0].bytes == texture.linear);
    reject("invalid_indexed_writeback", [&] { indexed_writeback(texture, src); });
    reject("invalid_indexed_writeback", [&] { indexed_writeback(target, std::span(src).first(4)); });
    reject("missing_range", [&] { indexed_texture(step, std::span(memory).last(1)); });
    reject("invalid_indexed_target_slot", [&] { indexed_target(step, memory, 8); });
    for (unsigned i : {3u, 4u, 5u, 6u, 7u}) {
        auto bad = desc;
        bad[i] ^= 1;
        reject("unsupported_indexed_texture", [&] { indexed_texture(bad, memory); });
    }
}

Image sampled(Word w, Word h, Word format, Word control) {
    auto d = image(source,w,h);
    d[1] = (d[1] & 0xc00000ffu) | (format << 20);
    d[3] = control;
    return d;
}

void standard_srgb() {
    const auto d = sampled(129,129,130,0x90900f2e);
    std::vector<uint8_t> data(4*65536);
    const std::array<uint8_t,4> texel{19,47,113,193};
    std::memcpy(data.data()+3*65536, texel.data(), 4);
    const std::array memory{Snapshot{source,data}};
    const auto view = indexed_texture(d,memory);
    check(view.format == IndexedSurfaceFormat::bgra8_srgb && !view.target &&
          view.bytes == data.size() && view.linear.size() == 129*129*4 &&
          !std::memcmp(view.linear.data()+view.linear.size()-4,texel.data(),4));
    const std::array truncated{Snapshot{source,std::span(data).first(data.size()-1)}};
    reject("missing_range",[&] { indexed_texture(d,truncated); });
    for (auto i : {1u,2u,3u,4u,5u,6u,7u}) {
        auto bad = d;
        bad[i] ^= i == 1 ? 1u<<29 : i == 2 ? 1u<<13 : 1u;
        reject("unsupported_indexed_texture",[&] { indexed_texture(bad,memory); });
    }
}

void sampled_256() {
    // Three blocks per row, two rows, including partial tiles on both axes.
    constexpr Word width = 17, height = 9;
    std::vector<uint8_t> src(3*2*256,0xcd), expected(width*height*4);
    for (Word block = 0; block < 6; ++block) {
        // Each block has two consecutive 4x8 strips in native order.
        for (Word i = 0; i < 64; ++i) {
            const Word x = (block%3)*8 + (i/32)*4 + i%4;
            const Word y = (block/3)*8 + (i/4)%8;
            if (x >= width || y >= height) continue;
            const std::array<uint8_t,4> pixel{uint8_t(x),uint8_t(y),uint8_t(block),0xaf};
            std::memcpy(src.data()+(block*64+i)*4,pixel.data(),4);
            std::memcpy(expected.data()+(width*y+x)*4,pixel.data(),4);
        }
    }
    const std::array memory{Snapshot{source,src}};
    const std::array truncated{Snapshot{source,std::span(src).first(src.size()-1)}};
    auto test = [&](Word format, Word control, IndexedSurfaceFormat host, bool arrayed) {
        const auto desc = sampled(width,height,format,control);
        const auto surface = indexed_texture(desc,memory);
        check(surface.address == source && surface.width == width && surface.height == height);
        check(surface.bytes == src.size() && surface.linear == expected && !surface.key_bytes);
        check(surface.format == host && surface.arrayed == arrayed && !surface.target);
        reject("invalid_indexed_writeback", [&] { indexed_writeback(surface,expected); });
        reject("missing_range", [&] { indexed_texture(desc,truncated); });
        for (unsigned i : {3u,4u,5u,6u,7u}) {
            auto bad = desc;
            bad[i] ^= 1;
            reject("unsupported_indexed_texture", [&] { indexed_texture(bad,memory); });
        }
    };
    test(56,0x90100fac,IndexedSurfaceFormat::rgba8_unorm,false);
    test(130,0x90100f2e,IndexedSurfaceFormat::bgra8_srgb,false);
    test(50,0xd0100fac,IndexedSurfaceFormat::rgb10a2_unorm,true);
    // Equal storage size cannot authorize a different channel order or dimension.
    for (const auto& bad : {sampled(width,height,56,0x90100f2e),
                            sampled(width,height,130,0x90100fac),
                            sampled(width,height,50,0x90100fac),
                            sampled(width,height,56,0xd0100fac)})
        reject("unsupported_indexed_texture", [&] { indexed_texture(bad,memory); });
}

void linear_r32_sample() {
    constexpr Word width = 512, height = 512;
    constexpr Address base = (Address{7} << 40) | source;
    auto d = image(base, width, height);
    d[1] = Word(base >> 40) | (22u << 20) | ((width - 1) << 30);
    d[3] = 0x90000204;
    std::vector<uint8_t> raw(width * height * 4);
    for (size_t i = 0; i < raw.size(); ++i) raw[i] = uint8_t(i ^ (i >> 11));
    const std::array memory{Snapshot{base,raw}};
    const auto sampled = indexed_texture(draw(d,width,height,false), memory);
    check(!sampled.target && !sampled.arrayed && !sampled.key_bytes &&
          sampled.format == IndexedSurfaceFormat::r32_float && sampled.pixel_bytes() == 4 &&
          sampled.width == width && sampled.height == height && sampled.address == base &&
          sampled.bytes == raw.size() && sampled.linear == raw);
    reject("invalid_indexed_writeback", [&] { indexed_writeback(sampled,raw); });
    const std::array short_input{Snapshot{base,std::span(raw).first(raw.size()-1)}};
    reject("missing_range", [&] { indexed_texture(d,short_input); });
    reject("unsupported_linear_data_image", [&] { linear_data_image(d); });
    reject("unsupported_linear_r8_image", [&] { linear_r8_image(d); });
    for (Word slot : {1u,2u,3u,4u,5u,6u,7u}) {
        auto bad = d;
        bad[slot] ^= slot == 1 ? (1u << 20) : slot == 2 ? (1u << 12) : 1u;
        reject("unsupported_linear_r32_image", [&] { linear_r32_image(bad); });
    }
    auto bad_pitch = d;
    bad_pitch[1] ^= 1u << 30;
    reject("invalid_linear_r32_extent", [&] { indexed_texture(bad_pitch,memory); });
}

void linear_r8_target() {
    constexpr Word width = 512, height = 512, info = 0x8004;
    const auto step = draw({},width,height,false,0,keys,0,info);
    std::vector<uint8_t> dst(width*height,0x71);
    dst[width] = 0x34;
    const std::array memory{Snapshot{dest,dst}};
    const auto target = indexed_target(step,memory);
    check(target.target && target.format == IndexedSurfaceFormat::r8_unorm && !target.key_bytes);
    auto d = image(dest,width,height);
    d[1] = (d[1] & 0xc00000ffu) | (1u << 20);
    d[3] = 0x90000204;
    const auto sampled = indexed_texture(d,memory);
    check(!sampled.target && sampled.format == target.format && sampled.linear == dst);
    reject("invalid_indexed_writeback", [&] { indexed_writeback(sampled,dst); });
    for (Word slot : {1u,4u,5u,6u,7u}) {
        auto bad = d;
        bad[slot] ^= slot == 1 ? (4u << 20) : 1u;
        reject("unsupported_linear_r8_image", [&] { indexed_texture(bad,memory); });
    }
    check(target.pixel_bytes() == 1 && target.width == width && target.height == height);
    check(target.address == dest && target.bytes == dst.size() && target.linear == dst);
    auto changed = target.linear;
    changed[width-1] = 0x99;
    changed.back() = 0;
    const auto writes = indexed_writeback(target,changed);
    check(writes.size() == 1 && writes[0].address == dest && writes[0].bytes == changed);
    check(dst[width-1] == 0x71 && dst.back() == 0x71);
    reject("invalid_indexed_writeback", [&] { indexed_writeback(target,std::span(dst).first(dst.size()-1)); });
    const std::array truncated{Snapshot{dest,std::span(dst).first(dst.size()-1)}};
    reject("missing_range", [&] { indexed_target(step,truncated); });
    reject("invalid_linear_r8_extent", [&] { indexed_target(draw({},320,1,false,0,keys,0,info),memory); });
    reject("unsupported_linear_r8_target", [&] { indexed_target(draw({},width,height,false,0,keys,0,info,1),memory); });
    reject("unsupported_indexed_target", [&] { indexed_target(draw({},width,height,false,info),memory); });
    // The final byte may be at the top of the 48-bit address space.
    Address base = (Address{1} << 48) - dst.size();
    auto get = [&](Word reg) -> std::optional<Word> {
        if (reg == 0x318) return Word(base >> 8);
        if (reg == 0x390) return Word(base >> 40);
        return register_value(step.registers,0xa000+reg);
    };
    check(linear_r8_target_from_cx(get) == LinearColor{base,width,height,dst.size()});
    base += 256;
    reject("invalid_linear_r8_extent", [&] { linear_r8_target_from_cx(get); });
}

void rg16_sampled_and_target() {
    constexpr Word width = 192, height = 11;
    const auto desc = sampled(width,height,29,0x91b0022c);
    std::vector<uint8_t> src(2*65536,0xa3), dst(width*height*4,0x7f);
    // R_X equation 27: x=8 selects bit 8, y=8 selects bits 8 and 12.
    // Their shared XOR term cancels at (8,8). x=128 begins a new block.
    src[256] = 1;
    src[4352] = 2;
    src[4096] = 3;
    src[65536] = 4;
    const std::array memory{Snapshot{source,src},Snapshot{dest,dst}};
    const auto step = draw(desc,width,height,false,0,keys,0,0x40714);
    const auto texture = indexed_texture(step,memory);
    check(texture.format == IndexedSurfaceFormat::rg16_float && !texture.arrayed && !texture.target);
    check(texture.bytes == src.size() && !texture.key_bytes && texture.linear.size() == dst.size());
    check(texture.linear[8*4] == 1 && texture.linear[8*width*4] == 2 &&
          texture.linear[(8*width+8)*4] == 3 && texture.linear[128*4] == 4);
    const auto target = indexed_target(step,memory);
    check(target.target && !target.arrayed && target.format == IndexedSurfaceFormat::rg16_float);
    check(target.width == width && target.height == height && target.linear == dst && !target.key_bytes);
    const auto writes = indexed_writeback(target,texture.linear);
    check(writes.size() == 1 && writes[0].address == dest && writes[0].bytes == texture.linear);
    check(dst[8*4] == 0x7f);
    reject("missing_range", [&] { indexed_texture(step,std::span(memory).last(1)); });
    reject("missing_range", [&] { indexed_target(step,std::span(memory).first(1)); });
    reject("unsupported_indexed_texture", [&] { indexed_texture(sampled(width,height,29,0x91b0022d),memory); });
    reject("unsupported_tiled_image", [&] { indexed_texture(sampled(width,height,27,0x91b0022c),memory); });
    auto bad = desc;
    bad[6] = 1;
    reject("unsupported_tiled_image", [&] { indexed_texture(bad,memory); });
    reject("unsupported_indexed_target", [&] { indexed_target(draw({},width,height,false,0x40714),memory); });
    reject("unsupported_indexed_target", [&] { indexed_target(draw({},width,height,false,0,keys,0,0x40715),memory); });
    reject("invalid_linear_data_extent", [&] { indexed_target(draw({},width-1,height,false,0,keys,0,0x40714),memory); });
}

void tiled_bgra_roundtrip() {
    constexpr Word width = 129, height = 128;
    const auto plain = draw({}, width, height, false, 0x8828);
    const auto fast = draw({}, width, height, false, 0xa828);
    std::vector<uint8_t> src(2 * 65536, 0x7a), mask(4096, 0xff);
    src[0] = 1;
    src[256] = 2;
    src[65536] = 3;
    const std::array memory{Snapshot{dest, src}, Snapshot{keys, mask}};
    const auto target = indexed_target(plain, std::span(memory).first(1));
    const auto expanded = indexed_target(fast, memory);
    check(target.target && !target.key_bytes && expanded.key_bytes == mask.size() &&
          expanded.key_address == keys && expanded.format == IndexedSurfaceFormat::bgra8_unorm);
    check(target.linear == expanded.linear && target.linear[0] == 1 &&
          target.linear[8*4] == 2 && target.linear[128*4] == 3);
    const auto roundtrip = indexed_writeback(target, target.linear);
    check(roundtrip.size() == 1 && roundtrip[0].address == dest && roundtrip[0].bytes == src);

    std::ranges::fill(mask, 0);
    const auto cleared = indexed_target(fast, memory);
    check(cleared.linear == std::vector<uint8_t>(width * height * 4));
    auto rendered = cleared.linear;
    rendered[8*4] = 12;
    const auto writes = indexed_writeback(cleared, rendered);
    check(writes.size() == 2 && writes[0].address == dest && writes[0].bytes[256] == 12 &&
          writes[0].bytes[65536] == 0 && writes[0].bytes[65536+4] == 0x7a);
    check(writes[1].address == keys && writes[1].bytes == std::vector<uint8_t>(mask.size(), 0xff));
    check(src[256] == 2 && src[65536] == 3 && mask.front() == 0);
    const std::array updated{Snapshot{dest, writes[0].bytes}, Snapshot{keys, writes[1].bytes}};
    check(indexed_target(fast, updated).linear == rendered);
    reject("missing_range", [&] { indexed_target(fast, std::span(memory).first(1)); });
    reject("missing_range", [&] { indexed_target(fast, std::span(memory).last(1)); });
    reject("indexed_cmask_alias", [&] { indexed_target(draw({}, width, height, false, 0xa828, dest+4096), memory); });
    reject("unsupported_indexed_cmask", [&] { indexed_target(draw({}, width, height, false, 0xa828, keys+256), memory); });
    reject("unsupported_indexed_cmask", [&] { indexed_target(draw({}, width, height, false, 0xa828, keys, 1), memory); });
    mask[0] = 0xff;
    reject("unsupported_indexed_cmask_codes", [&] { indexed_target(fast, memory); });

    const auto display = draw({}, 3840, 2160, false, 0xa828);
    const auto layout = indexed_tiled_bgra_target_from_cx([&](Word i) {
        return register_value(display.registers, 0xa000+i);
    });
    check(layout.color.size == 33423360 && layout.cmask_bytes == 81920);
}

void acquired_float_key_backing() {
    // Two 512x256 metadata blocks. Only 10 color tiles have active keys.
    constexpr Word w=513,h=128;
    const auto step = draw({},w,h,true,0x10040730);
    auto layout = float_dcc_target_from_cx([&](Word i){ return register_value(step.registers,0xa000+i); });
    check(layout.key_bytes == 10*256);
    std::vector<uint8_t> data(layout.color.size), page(8192,0x5b);
    std::fill_n(page.begin(),layout.key_bytes,0);
    const std::array memory{Snapshot{dest,data},Snapshot{keys,page}};
    const BufferRange grid{keys,page.size()};
    check(validate_float_dcc_key_backing(layout,memory,grid,4) == page.size());
    const auto target = indexed_target(step,memory);
    auto writes = indexed_writeback(target,target.linear);
    check(writes.size()==2 && writes[1].bytes.back()==0x5b);
    validate_float_dcc_key_suffix(layout,memory,writes[1],grid,4);
    for (auto wrong : {BufferRange{},BufferRange{keys+4096,8192},BufferRange{keys,4096}}) {
        reject("unproven_dcc_key_backing",[&]{ validate_float_dcc_key_backing(layout,memory,wrong,4); });
    }
    for (size_t changed : {layout.key_bytes-1,layout.key_bytes,page.size()-1}) {
        auto bad = writes[1];
        bad.bytes[changed] ^= 1;
        reject("invalid_dcc_key_write",[&]{ validate_float_dcc_key_suffix(layout,memory,bad,grid,4); });
    }
    const std::array alias{memory[1],Snapshot{keys+4096,std::span(page).last(4096)}};
    reject("overlapping_snapshot",[&]{ validate_float_dcc_key_backing(layout,alias,grid,4); });
    page.resize(12288);
    const std::array oversized{Snapshot{keys,page}};
    reject("invalid_dcc_snapshot",[&]{ validate_float_dcc_key_backing(layout,oversized,{keys,12288},4); });
    const auto tile = color_tiles(dest,3840,2160,TiledPixelFormat::rgba16_float);
    check(tile.size/256==261120);
    page.resize(294912);
    const std::array full{Snapshot{keys,page}};
    check(validate_float_dcc_key_backing({tile,keys,tile.size/256},full,{keys,page.size()},4)==page.size());
}

void plain_float_roundtrip() {
    for (Word info : {0x40730u,0x40738u}) {
        const bool wide = info == 0x40738;
        const Word pixel = wide ? 16 : 8;
        const auto format = wide ? IndexedSurfaceFormat::rgba32_float : IndexedSurfaceFormat::rgba16_float;
        for (Word width : {1u,wide ? 65u : 129u}) {
            const Word height = width == 1 ? 1 : 65;
            const auto step = draw({},width,height,false,info);
            std::vector<uint8_t> native((width == 1 ? 1 : 4)*65536,0x5d);
            native[0] = 1;
            if (width > 1) native[65536+(wide ? 1024 : 0)] = 2;
            const std::array memory{Snapshot{dest,native}};
            const auto target = indexed_target(step,memory);
            check(target.target && target.format == format && target.address == dest &&
                  !target.key_bytes && !target.key_address && target.bytes == native.size() &&
                  target.linear.size() == width*height*pixel && target.linear.front() == 1);
            if (width > 1) check(target.linear[(width-1)*pixel] == 2);
            auto rendered = target.linear;
            rendered.back() = 7;
            rendered.front() = 42;
            const auto writes = indexed_writeback(target,rendered);
            check(writes.size() == 1 && writes[0].address == dest &&
                  writes[0].bytes.size() == native.size() && writes[0].bytes.back() == 0x5d &&
                  writes[0].bytes.front() == 42 && native.front() == 1);
            const std::array next{Snapshot{dest,writes[0].bytes}};
            auto d = image(dest,width,height);
            d[1] = (d[1]&0xc00000ffu) | ((wide ? 77u : 71u)<<20);
            d[3] = 0x91b00fac;
            const auto sampled = indexed_texture(d,next);
            check(!sampled.target && sampled.format == format && sampled.linear == rendered &&
                  !sampled.key_bytes && indexed_surfaces_overlap(target,sampled));
            reject("invalid_indexed_writeback",[&] { indexed_writeback(sampled,rendered); });
            const std::array truncated{Snapshot{dest,std::span(native).first(native.size()-1)}};
            reject("missing_range",[&] { indexed_target(step,truncated); });
        }
        reject("unsupported_plain_float_target",[&] {
            indexed_target(draw({},1,1,true,info),{});
        });
    }
}

void rgba32_dcc_roundtrip() {
    constexpr Word w = 65, h = 65;
    const auto step = draw({}, w, h, true, 0x10040738);
    auto d = image(dest,w,h,keys);
    d[1] = (d[1] & 0xc00000ffu) | (77u << 20);
    const auto layout = rgba32_dcc_sample_ranges(d);
    check(layout.bytes == 4*65536 && layout.key_bytes == 1024 && layout.key_address == keys);
    const auto tile = color_tiles(dest,w,h,TiledPixelFormat::rgba32_float);
    // Equation 27 uses x6 and y6 in the XOR even at the next tile origin.
    check(guest_surface_offset(tile,1,0) == 16 && guest_surface_offset(tile,0,1) == 32 &&
          guest_surface_offset(tile,64,0) == 65536+1024 &&
          guest_surface_offset(tile,0,64) == 2*65536+2048 &&
          guest_surface_offset(tile,64,64) == 3*65536+3072);
    std::vector<uint8_t> color(layout.bytes,0x71), page(4096,0x39);
    std::fill_n(page.begin(),layout.key_bytes,0xff);
    const std::array memory{Snapshot{dest,color},Snapshot{keys,page}};
    const auto target = indexed_target(step,memory);
    check(target.target && target.pixel_bytes() == 16 && target.format == IndexedSurfaceFormat::rgba32_float &&
          target.linear.size() == w*h*16 && target.key_bytes == page.size());
    auto rendered = target.linear;
    for (size_t i=0; i<rendered.size(); ++i) rendered[i] = uint8_t(i ^ (i >> 8));
    const auto writes = indexed_writeback(target,rendered);
    check(writes.size() == 2 && writes[1].bytes == page && writes[0].bytes.back() == 0x71);
    const std::array updated{Snapshot{dest,writes[0].bytes},Snapshot{keys,writes[1].bytes}};
    const auto sample = indexed_texture(d,updated);
    check(!sample.target && sample.pixel_bytes() == 16 && sample.key_bytes == 1024 &&
          sample.linear == rendered && indexed_surfaces_overlap(sample,target));
    for (uint8_t key : {0,0x40,0x80,0xc0}) {
        std::fill_n(page.begin(),1024,key);
        const auto clear = indexed_texture(d,memory);
        const Word rgb = (key & 0x80) ? 0x3f800000u : 0;
        const std::array<Word,4> pixel{rgb,rgb,rgb,(key & 0x40) ? 0x3f800000u : 0};
        check(!std::memcmp(clear.linear.data(),pixel.data(),16));
    }
    std::fill_n(page.begin(),1024,0x10);
    color[0] = 1;
    color[256] = 2;
    const auto expanded = indexed_target(step,memory);
    check(expanded.linear[16] == 1 && expanded.linear[8*16] == 2);
    page[1023] = 0xff;
    reject("mixed_dcc_keys",[&]{ indexed_texture(d,memory); });
    const std::array short_keys{memory[0],Snapshot{keys,std::span(page).first(1023)}};
    reject("invalid_dcc_snapshot",[&]{ indexed_target(step,short_keys); });
    auto bad = d;
    bad[6] ^= 1;
    reject("unsupported_rgba32_sample",[&]{ indexed_texture(bad,memory); });
    bad = d;
    bad[7] = Word(dest >> 16);
    reject("invalid_dcc_range",[&]{ indexed_texture(bad,memory); });
}

void rgba16_dcc_roundtrip() {
    constexpr Word info = 0x10040730;
    const auto step = draw({}, 256, 256, true, info);
    std::vector<uint8_t> color(256*256*8, 0x71), page(4096, 0);
    // Keys cover 256 bytes of color each. The rest of this captured page
    // is unrelated to the target and must survive even a full clear.
    for (std::size_t i = 2048; i < page.size(); ++i) page[i] = uint8_t(i);
    const std::array memory{Snapshot{dest, color}, Snapshot{keys, page}};
    const auto target = indexed_target(step, memory);
    check(target.target && !target.arrayed && target.format == IndexedSurfaceFormat::rgba16_float);
    check(target.pixel_bytes() == 8 && target.key_bytes == page.size() && target.bytes == color.size());
    check(target.linear == std::vector<uint8_t>(color.size()));
    const std::array<uint8_t,8> pixel{0x00,0x3c,0x00,0x38,0x01,0x34,0x80,0x40};
    auto rendered = target.linear;
    std::memcpy(rendered.data()+8*8, pixel.data(), pixel.size());
    std::memcpy(rendered.data()+256*64*8, pixel.data(), pixel.size());
    const auto writes = indexed_writeback(target, rendered);
    check(writes.size() == 2 && writes[0].address == dest && writes[1].address == keys);
    // Eight-byte R_X equation: x=8 sets bits 8 and 13.
    std::vector<uint8_t> expected(color.size());
    std::memcpy(expected.data()+8448, pixel.data(), pixel.size());
    std::memcpy(expected.data()+2*65536+2048, pixel.data(), pixel.size());
    auto expected_page = page;
    std::fill_n(expected_page.begin(), 2048, 0xff);
    check(writes[0].bytes == expected && writes[1].bytes == expected_page);
    check(color[8448] == 0x71 && page.front() == 0);
    const std::array updated{Snapshot{dest, writes[0].bytes}, Snapshot{keys, writes[1].bytes}};
    check(indexed_target(step, updated).linear == rendered);
    auto d = image(dest,256,256,keys);
    d[1] = (d[1] & 0xc00000ffu) | (71u << 20);
    const auto sampled = indexed_texture(d,updated);
    check(!sampled.target && !sampled.arrayed && sampled.format == IndexedSurfaceFormat::rgba16_float);
    check(sampled.linear == rendered && sampled.pixel_bytes() == 8 && sampled.key_bytes == 2048 &&
          sampled.key_address == keys && indexed_surfaces_overlap(sampled,target));
    reject("invalid_indexed_writeback", [&] { indexed_writeback(sampled,rendered); });
    reject("missing_range", [&] { indexed_texture(d,std::span(memory).first(1)); });
    reject("missing_range", [&] { indexed_texture(d,std::span(memory).last(1)); });
    for (unsigned i : {4u,5u,6u}) {
        auto bad = d;
        bad[i] ^= 1;
        reject("unsupported_rgba16_sample", [&] { indexed_texture(bad,memory); });
    }
    reject("invalid_indexed_writeback", [&] { indexed_writeback(target, std::span(rendered).first(256*256*4)); });
    reject("unsupported_rgba16_dcc_target", [&] { indexed_target(draw({},256,256,true,info,keys,1),memory); });
    reject("missing_range", [&] { indexed_target(step, std::span(memory).last(1)); });
    reject("missing_range", [&] { indexed_target(step, std::span(memory).first(1)); });
    const std::array truncated{memory[0], Snapshot{keys, std::span(page).first(4095)}};
    reject("invalid_dcc_snapshot", [&] { indexed_target(step, truncated); });
    const std::array ambiguous{memory[0], memory[1], Snapshot{keys+2048, std::span(page).last(1)}};
    reject("overlapping_snapshot", [&] { indexed_target(step, ambiguous); });
    page[2047] = 0xff;
    reject("mixed_dcc_keys", [&] { indexed_target(step, memory); });
    reject("mixed_dcc_keys", [&] { indexed_texture(d,memory); });
    for (uint8_t key : {0x40,0x80,0xc0}) {
        std::fill_n(page.begin(),2048,key);
        const auto clear = indexed_target(step,memory);
        check(indexed_texture(d,memory).linear == clear.linear);
        for (size_t i=0; i<clear.linear.size(); i+=2) {
            const bool one = key & ((i%8 == 6) ? 0x40 : 0x80);
            check(!clear.linear[i] && clear.linear[i+1] == (one ? 0x3c : 0));
        }
        const auto stored = indexed_writeback(clear,clear.linear);
        check(stored[0].bytes == clear.linear && stored[1].bytes == expected_page);
    }
    std::fill_n(page.begin(), 2048, 0x10);
    reject("unsupported_dcc_key", [&] { indexed_target(step, memory); });
    reject("unsupported_dcc_key", [&] { indexed_texture(d,memory); });

    // An uncompressed partial tile carries both untouched pixels and
    // inactive storage. Only the final active texel changes.
    const auto partial = draw({}, 129, 65, true, info);
    std::vector<uint8_t> native(4*65536, 0x7d), active(native.size()/256, 0xff);
    const std::array exact{Snapshot{dest, native}, Snapshot{keys, active}};
    const auto partial_target = indexed_target(partial, exact);
    check(partial_target.key_bytes == active.size() && partial_target.linear.size() == 129*65*8);
    auto changed = partial_target.linear;
    std::memcpy(changed.data()+changed.size()-8, pixel.data(), pixel.size());
    const auto result = indexed_writeback(partial_target, changed);
    auto padded = native;
    // (128,64) starts tile three, with Y6 setting bit 11.
    std::memcpy(padded.data()+3*65536+2048, pixel.data(), pixel.size());
    check(result.size() == 2 && result[0].bytes == padded && result[1].bytes == active);
}

void unorm_dcc_views() {
    constexpr Word w=129,h=9;
    for (bool single : {true,false}) {
        auto d = image(dest,w,h,keys);
        d[1] = (d[1] & ~(511u << 20)) | ((single?1u:23u)<<20);
        d[3] = single?0x91b00204:0x91b0022c;
        d[6] = (d[6]&0xff000000) | (single?0x2b0000:0x6b0000);
        const auto step = draw(d,w,h,true,single?0x10008004:0x10008014,keys,0);
        std::vector<uint8_t> color(single?65536:131072,0xab), meta(single?256:4096,0xff);
        const std::array memory{Snapshot{dest,color},Snapshot{keys,meta}};
        const auto target = indexed_target(step,memory);
        const auto sample = indexed_texture(step,memory);
        check(target.target && !sample.target && sample.linear==target.linear &&
              sample.linear.size()==w*h*(single?1:4));
        const auto output = indexed_writeback(target,sample.linear);
        check(output.size()==2 && output[0].bytes==color && output[1].bytes==meta);
        reject("invalid_indexed_writeback",[&]{ indexed_writeback(sample,sample.linear); });
        d[6] ^= 0x400000;
        reject(single?"unsupported_r8_dcc_sample":"unsupported_rg16_dcc_sample",
               [&]{ indexed_texture(d,memory); });
    }
}

void rgb11_single_level() {
    constexpr Word w=129,h=9;
    auto descriptor = image(dest,w,h,keys);
    descriptor[1] = (descriptor[1] & ~(511u << 20)) | (36u << 20);
    descriptor[3] = 0x91b003ac;
    const auto step = draw(descriptor,w,h,true,0x10040718,keys,0x13572468);
    std::vector<uint8_t> color(2*65536,0xab), meta(4096,0xff);
    color[0]=1;
    color[4]=2;
    color[4096]=3;
    color[65536]=4;
    const std::array memory{Snapshot{dest,color},Snapshot{keys,meta}};
    const auto target = indexed_target(step,memory);
    const auto sampled = indexed_texture(step,memory);
    check(target.target && !sampled.target && target.format == IndexedSurfaceFormat::rg11b10_float &&
          sampled.format == target.format && sampled.linear == target.linear && sampled.width == w &&
          sampled.height == h && sampled.linear.size() == w*h*4 && sampled.linear[0] == 1 &&
          sampled.linear[4] == 2 && sampled.linear[4*(8*w+8)] == 3 && sampled.linear[4*128] == 4);
    reject("invalid_indexed_writeback",[&] { indexed_writeback(sampled,sampled.linear); });
    auto edited = target.linear;
    edited[4*(8*w+8)] = 0x55;
    auto expected = color;
    expected[4096] = 0x55;
    const auto writes = indexed_writeback(target,edited);
    check(writes.size() == 2 && writes[0].bytes == expected && writes[1].bytes == meta);
    std::ranges::fill(meta,0x10);
    const auto single = indexed_texture(step,memory);
    check(single.linear[4] == 1 && single.linear[4*128] == 4);
    for (uint8_t k : {0,0x40,0x80,0xc0,0x20}) {
        std::ranges::fill(meta,k);
        const auto cleared = indexed_target(step,memory);
        const Word value = k == 0x20 ? 0x13572468u : (k & 0x80) ? 0x781e03c0u : 0;
        check(std::memcmp(cleared.linear.data(),&value,4) == 0);
        if (k != 0x20) check(indexed_texture(step,memory).linear == cleared.linear);
        else reject("missing_dcc_clear_word",[&] { indexed_texture(step,memory); });
        const auto saved = indexed_writeback(cleared,cleared.linear);
        check(std::ranges::all_of(saved[1].bytes,[](uint8_t x) { return x == 0xff; }));
    }
    meta.back() = 0xff;
    reject("mixed_dcc_keys",[&] { indexed_texture(step,memory); });
    descriptor[5] |= 0x80;
    reject("unsupported_indexed_float_sample",[&] { indexed_texture(descriptor,memory); });
}

void packed_mip_zero() {
    constexpr std::size_t tile = 65536, mip = 2*tile;
    // Materialized keys make the nonzero clear register inactive.
    const auto step = draw({},256,256,true,0x10040718,keys,0x1e0000,0x8828,8);
    std::vector<uint8_t> src(6*tile,0x73), meta(1536,0xff);
    for (std::size_t i=0; i<mip; ++i) src[i] = uint8_t(i ^ (i>>9));
    // Equation 27 at (8,8) and the first pixel of each other tile.
    src[mip+4096] = 1;
    src[mip+tile] = 2;
    src[mip+2*tile] = 3;
    src[mip+3*tile] = 4;
    const std::array memory{Snapshot{dest,src},Snapshot{keys,meta}};
    const auto target = indexed_target(step,memory);
    check(target.target && !target.arrayed && target.format == IndexedSurfaceFormat::rg11b10_float);
    check(target.width == 256 && target.height == 256 && target.pixel_bytes() == 4);
    check(target.address == dest && target.bytes == src.size() &&
          target.key_address == keys && target.key_bytes == meta.size());
    check(target.linear.size() == 4*tile && target.linear[(8*256+8)*4] == 1 &&
          target.linear[128*4] == 2 && target.linear[128*256*4] == 3 &&
          target.linear[(128*256+128)*4] == 4);
    auto rendered = target.linear;
    rendered[(8*256+8)*4+3] = 0x99;
    rendered[(128*256+128)*4] = 0x81;
    auto expected = src;
    expected[mip+4096+3] = 0x99;
    expected[mip+3*tile] = 0x81;
    const auto writes = indexed_writeback(target,rendered);
    check(writes.size() == 2 && writes[0].address == dest && writes[0].bytes == expected &&
          writes[1].address == keys && writes[1].bytes == meta && src[mip+3*tile] == 4);
    reject("invalid_indexed_writeback", [&] { indexed_writeback(target,src); });
    reject("missing_range", [&] { indexed_target(draw({},256,256,true,0x10040718),memory); });
    reject("missing_range", [&] { indexed_target(step,std::span(memory).first(1)); });
    const std::array truncated{Snapshot{dest,std::span(src).first(4*tile)},memory[1]};
    reject("missing_range", [&] { indexed_target(step,truncated); });
    meta.back() = 0;
    reject("unmaterialized_packed_dcc", [&] { indexed_target(step,memory); });
    std::ranges::fill(meta,0x10);
    const auto clear = indexed_target(step,memory);
    check(clear.linear[(8*256+8)*4]==1 && clear.linear[(8*256+9)*4]==1);
    auto materialized = indexed_writeback(clear,clear.linear);
    for (size_t i=0;i<src.size();++i)
        check(materialized[0].bytes[i]==src[(i & ~size_t{255}) + i%4]);
    check(materialized[1].bytes==std::vector<uint8_t>(1536,0xff));
    std::ranges::fill(meta,0);
    check(indexed_target(step,memory).linear==std::vector<uint8_t>(4*tile));
    std::ranges::fill(meta,0x20);
    reject("unmaterialized_packed_dcc", [&] { indexed_target(step,memory); });
}

void packed_roundtrip() {
    constexpr Word width = 129, height = 128;
    const auto step = draw(image(dest, width, height, keys), width, height, true);
    std::vector<uint8_t> src(2 * 65536, 0xab), plane(4096, 0x10);
    src[0] = 1;
    src[256] = 2;
    src[65536] = 3;
    const std::array memory{Snapshot{dest, src}, Snapshot{keys, plane}};
    const auto target = indexed_target(step, memory);
    const auto texture = indexed_texture(step, memory);
    check(target.linear == texture.linear && indexed_surfaces_overlap(texture, target));
    check(!target.arrayed && !texture.arrayed);
    check(target.format == IndexedSurfaceFormat::rgb10a2_unorm && target.key_address == keys);
    check(target.linear[0] == 1 && target.linear[4] == 1 && target.linear[8*4] == 2 &&
          target.linear[128*4] == 3);
    auto rendered = target.linear;
    for (std::size_t i = 0; i < rendered.size(); ++i) rendered[i] = uint8_t(i ^ (i >> 8));
    const auto writes = indexed_writeback(target, rendered);
    check(writes.size() == 2 && writes[0].address == dest && writes[1].address == keys);
    check(writes[1].bytes == std::vector<uint8_t>(4096, 0xff));
    // x=129 is inactive, but must retain the expanded texel once keys are FF.
    check(writes[0].bytes[65536+4] == 3 && src[65536+4] == 0xab && plane.front() == 0x10);
    const std::array updated{Snapshot{dest, writes[0].bytes}, Snapshot{keys, writes[1].bytes}};
    check(indexed_texture(step, updated).linear == rendered);
    reject("missing_range", [&] { indexed_target(step, std::span(memory).first(1)); });
    reject("missing_range", [&] { indexed_texture(step, std::span(memory).last(1)); });
    const std::array ambiguous{memory[0], memory[1], memory[1]};
    reject("overlapping_snapshot", [&] { indexed_target(step, ambiguous); });
    plane.back() = 0;
    reject("mixed_dcc_keys", [&] { indexed_texture(step, memory); });
}
}
int main() {
    unorm_dcc_targets();
    standard_to_linear();
    standard_srgb();
    sampled_256();
    linear_r8_target();
    linear_r32_sample();
    rg16_sampled_and_target();
    tiled_bgra_roundtrip();
    plain_float_roundtrip();
    acquired_float_key_backing();
    rgba16_dcc_roundtrip();
    rgba32_dcc_roundtrip();
    packed_roundtrip();
    unorm_dcc_views();
    rgb11_single_level();
    packed_mip_zero();
}
