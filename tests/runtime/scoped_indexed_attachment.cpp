#include "scoped_indexed_attachment.hpp"

#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("attachment assertion " + std::to_string(line));
}

void reject(IndexedPassBindings pass, auto mutate, std::string_view reason) {
    mutate(pass.cx);
    try { (void)resolve_indexed_attachment(pass); }
    catch (const gpu::Error& error) {
        check(error.offset == pass.draw && error.reason == reason);
        return;
    }
    throw std::runtime_error("invalid indexed attachment accepted");
}
}

int main() try {
    constexpr uint64_t color = (3ull << 40) + 0x1000000, keys = color + 0x400000;
    constexpr uint32_t low = uint32_t(color >> 8), meta = uint32_t(keys >> 8);
    IndexedPassBindings packed{.draw=17,.cx={
        {0x8e,15},{0x8f,15},{0x1c5,4},{0x318,low},{0x390,3},{0x31b,0},
        {0x31c,0x10008024},{0x31d,0},{0x31e,0x180028},{0x31f,0},{0x398,0},
        {0x321,low},{0x3a0,3},{0x325,meta},{0x3a8,3},
        {0x3b0,(1023u<<14)|1023},{0x3b8,0x4dc6c000}}};
    const auto a = resolve_indexed_attachment(packed);
    check(a.format == IndexedAttachmentFormat::rgb10a2_dcc && a.width == 1024 && a.height == 1024 &&
          a.row_bytes == 4096 && a.color.address == color && a.color.bytes == 4194304 &&
          a.keys.address == keys && a.keys.bytes == 16384);

    // Independent tile and metadata padding on a non-square view. The same
    // backing interpreted by the corresponding sampled T# must match.
    auto odd = packed;
    odd.cx[0x3b0] = (512u<<14)|128;
    const auto b = resolve_indexed_attachment(odd);
    const std::array<uint32_t,8> image{low,0x03200003,(128u<<14)|128,0x91b00fac,
                                        0,0x700000,0x6b0000,uint32_t(keys>>16)};
    const auto sample = gpu::dcc_sampled_layout(image);
    check(b.width == 513 && b.height == 129 && b.color.bytes == 10*65536 && b.keys.bytes == 8192);
    check(b.color.address == sample.color.address && b.color.bytes == sample.color.bytes &&
          b.keys.address == sample.keys.address && b.keys.bytes == sample.keys.bytes);

    auto linear = packed;
    auto& c = linear.cx;
    c[0x8f] = 0xff;
    c[0x1c5] = 0x44;
    c[0x31c] = 0x8828;
    c[0x31e] = 0x48;
    c[0x321] = c[0x3a0] = c[0x325] = c[0x3a8] = 0;
    c[0x3b8] = 0x4dc00000;
    c[0x3b0] = (255u<<14)|255;
    auto rg = linear;
    rg.cx[0x31c] = 0x40714;
    for (auto mask : {3u,15u}) {
        rg.cx[0x8e] = mask;
        const auto plane = resolve_indexed_attachment(rg);
        check(plane.format == IndexedAttachmentFormat::rg16_float_linear &&
              plane.row_bytes == 1024 && plane.color.bytes == 262144 && !plane.keys.bytes);
    }
    reject(rg,[](auto& cx){ cx[0x8e] = 1; },"unsupported_indexed_attachment_exports");
    reject(linear,[](auto& cx){ cx[0x8e] = 3; },"unsupported_indexed_attachment_exports");
    reject(rg,[](auto& cx){ cx[0x3b8] = 0x4dc6c000; },"unsupported_indexed_attachment_layout");
    reject(rg,[](auto& cx){ cx[0x325] = 1; },"unsupported_indexed_attachment_layout");
    auto tiled = linear;
    tiled.cx[0x3b8] = 0x4dc6c000;
    reject(tiled,[](auto&) {},"unsupported_indexed_attachment_layout");
    const auto t = resolve_indexed_attachment(tiled,true);
    check(t.format==IndexedAttachmentFormat::bgra8_tiled && t.color.bytes==262144 &&
          t.color.address==color && !t.keys.bytes);
    for (auto reg : {0x31c,0x31e,0x325,0x321,0x3b8}) {
        auto bad=tiled;
        bad.cx[reg]^=1;
        try { resolve_indexed_attachment(bad,true); check(false); }
        catch (const gpu::Error& e) { check(e.reason=="unsupported_indexed_attachment_layout"); }
    }
    const auto d = resolve_indexed_attachment(linear);
    check(d.format == IndexedAttachmentFormat::bgra8_linear && d.width == 256 && d.height == 256 &&
          d.row_bytes == 1024 && d.color.address == color && d.color.bytes == 262144 &&
          !d.keys.address && !d.keys.bytes);
    c[0x3b0] = (191u<<14)|4;
    c[0x318] += 1;
    const auto e = resolve_indexed_attachment(linear);
    check(e.row_bytes == 768 && e.color.bytes == 3840 && e.color.address == color+256);

    for (const auto& p : {packed,linear}) {
        for (auto [reg,value] : p.cx)
            reject(p,[&](auto& cx) { cx.erase(reg); },"missing_indexed_attachment_register");
        for (auto reg : {0x390,0x398,0x3a0,0x3a8})
            reject(p,[&](auto& cx) { cx[reg] = 256; },"invalid_indexed_attachment_address");
        for (auto reg : {0x31b,0x31d,0x31f})
            reject(p,[&](auto& cx) { cx[reg] = 1; },"unsupported_indexed_attachment_view");
        for (auto reg : {0x31c,0x31e,0x3b8,0x321})
            reject(p,[&](auto& cx) { cx[reg] ^= 1; },"unsupported_indexed_attachment_layout");
        for (auto reg : {0x8e,0x8f,0x1c5})
            reject(p,[&](auto& cx) { cx[reg] ^= 8; },"unsupported_indexed_attachment_exports");
        reject(p,[](auto& cx) { cx[0x8e] = 0xff; },"unsupported_indexed_attachment_exports");
        reject(p,[](auto& cx) { cx[0x3b0] |= 1u<<28; },"unsupported_indexed_attachment_view");
    }
    reject(packed,[](auto& cx) { cx[0x325] = low; },"invalid_dcc_range");
    reject(packed,[](auto& cx) { ++cx[0x325]; },"invalid_dcc_range");
    reject(packed,[](auto& cx) { cx[0x325] = cx[0x3a8] = 0; },"invalid_dcc_range");
    reject(packed,[](auto& cx) { ++cx[0x318]; ++cx[0x321]; },"tiled_alignment");
    reject(linear,[](auto& cx) { cx[0x325] = meta; },"unsupported_indexed_attachment_layout");
    reject(linear,[](auto& cx) { cx[0x3b0] += 1u<<14; },"invalid_linear_bgra_extent");
    reject(linear,[](auto& cx) { cx[0x390] = 255; cx[0x318] = UINT32_MAX; },"buffer_overflow");
    return 0;
} catch (const gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
