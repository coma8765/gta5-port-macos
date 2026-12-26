#include "gpu/indexed_surface.hpp"

#include <stdexcept>
#include <string_view>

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
                     Word tiled_info = 0, Address mask = keys, Word clear = 0,
                     Word linear_info = 0x8828) {
    const std::array<Word,28> cx{
        0x318, Word(dest >> 8), 0x390, Word(dest >> 40), 0x31b, 0,
        0x31c, tiled_info ? tiled_info : (packed ? 0x10008024u : linear_info),
        0x31d, 0, 0x31e, packed ? 0x180028u : 0x48u,
        0x3b0, ((width-1) << 14) | (height-1), 0x3b8, packed || tiled_info ? 0x4dc6c000u : 0x4dc00000u,
        0x325, Word(keys >> 8), 0x3a8, Word(keys >> 40),
        0x31f, Word(mask >> 8), 0x398, Word(mask >> 40), 0x323, clear, 0x324, 0
    };
    const std::array snapshots{Snapshot{0x20000, {reinterpret_cast<const uint8_t*>(cx.data()), sizeof(cx)}}};
    std::vector<Word> commands{0xc0039f00, 0x20000, 0, 0x80000000, cx.size()/2, 0xc0097600, 0xb, 16};
    commands.insert(commands.end(), texture.begin(), texture.end());
    commands.insert(commands.end(), {0xc0002f00, 1, 0xc0012600, 0x30000, 0, 0xc0001300, 6,
        0xc0017a00, 0x20000243, 0x400, 0xc0033500, 6, 0, 6, 0});
    const auto queue = CommandReducer{}.reduce_indexed({commands, snapshots}, 0x10000);
    return std::get<IndexedDrawStep>(queue.steps.at(0));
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
    check(!target.arrayed && !texture.arrayed);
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
    standard_to_linear();
    sampled_256();
    rg16_sampled_and_target();
    tiled_bgra_roundtrip();
    packed_roundtrip();
}
