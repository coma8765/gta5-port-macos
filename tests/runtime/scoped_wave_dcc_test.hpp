#pragma once
#include "scoped_wave_dcc.hpp"
#include <string_view>

namespace {
void scoped_wave_dcc_test() {
    using namespace ps5::runtime::live_profile;
    using W = uint32_t;
    auto make = [](W w, W h, W depth) {
        return std::array<W,8>{0x10000,((w-1)<<30) | (71u<<20) | 1u,
            ((w-1)>>2) | ((h-1)<<14),0xa1b00fac,depth-1,0x700001,0x406b0000,0x2000001};
    };
    auto rejects = [](auto action, std::string_view code) {
        try { action(); }
        catch (const std::runtime_error& e) {
            if (e.what() == code) return;
            throw;
        }
        throw std::runtime_error("invalid_wave_dcc_accepted");
    };
    const auto d = make(64,64,64);
    const auto full = plan_wave_dcc(d,true,15);
    check(full.image.address == 0x10001000000ull && full.image.bytes == 0x400000);
    check(full.keys.address == 0x20000014000ull && full.keys.bytes == 0x4000);
    auto expanded = d;
    expanded[6] = expanded[7] = 0;
    check(full.descriptor == expanded);
    std::vector<uint8_t> color(full.image.bytes,0xab), keys(full.keys.bytes,0);
    expand_wave_dcc(full,color,keys);
    check(std::ranges::all_of(color,[](auto b){ return !b; }));
    std::array<W,4> rgba{0x3f800000,0,0,0};
    full.image.access(color,std::array{0u,0u,1u},rgba);
    full.image.access(color,std::array{0u,0u,8u},rgba);
    // Reversed layer bits feed address bits 8..11.
    check(color[65536+0x800+1] == 0x3c && color[8*65536+0x100+1] == 0x3c);
    check(std::ranges::count(color,0) == 0x400000-2);

    const auto p = plan_wave_dcc(make(129,65,2),true,15);
    check(p.image.bytes == 8*65536 && p.keys.bytes == 2048);
    color.resize(p.image.bytes);
    keys.resize(p.keys.bytes);
    auto texel = [&](size_t at) {
        uint64_t value;
        std::memcpy(&value,color.data()+at,8);
        return value;
    };
    auto clear = [&](uint8_t code, uint64_t expected) {
        std::ranges::fill(keys,code);
        expand_wave_dcc(p,color,keys);
        for (size_t i=0; i<color.size(); i+=8) check(texel(i) == expected);
        check(std::ranges::all_of(keys,[=](auto b){ return b == code; }));
    };
    clear(0x40,0x3c00000000000000ull);
    clear(0x80,0x00003c003c003c00ull);
    clear(0xc0,0x3c003c003c003c00ull);
    clear(0,0);
    for (size_t i=0; i<keys.size(); ++i) {
        const uint64_t value = 0x1234567800000000ull+i;
        std::memcpy(color.data()+256*i,&value,8);
    }
    const auto before = color;
    std::ranges::fill(keys,0xff);
    expand_wave_dcc(p,color,keys);
    check(before == color);
    std::ranges::fill(keys,0x10);
    expand_wave_dcc(p,color,keys);
    for (size_t i=0; i<color.size(); i+=8) check(texel(i) == 0x1234567800000000ull+i/256);

    const auto prior = color;
    for (auto code : {0x20,0x11,0xfe,0}) {
        std::ranges::fill(keys,code);
        if (!code) keys.back() = 0xff;
        rejects([&]{ expand_wave_dcc(p,color,keys); },"unsupported_scoped_wave_dcc_keys");
    }
    constexpr auto storage = "invalid_scoped_wave_dcc_storage";
    rejects([&]{ expand_wave_dcc(p,color,std::span(keys).subspan(1)); },storage);
    rejects([&]{ expand_wave_dcc(p,std::span(color).subspan(1),keys); },storage);
    rejects([&]{ expand_wave_dcc(p,color,std::span(color).last(keys.size())); },storage);
    check(prior == color);

    constexpr auto layout = "unsupported_scoped_wave_dcc_layout";
    constexpr auto image = "unsupported_scoped_wave_image";
    constexpr auto range = "invalid_scoped_wave_dcc_range";
    auto bad = [&](unsigned index, W value, std::string_view code) {
        auto altered = d;
        altered[index] = value;
        rejects([&]{ plan_wave_dcc(altered,true,15); },code);
    };
    rejects([&]{ plan_wave_dcc(d,false,15); },layout);
    rejects([&]{ plan_wave_dcc(d,true,7); },image);
    bad(0,d[0]|1,layout);
    bad(1,d[1]^(1u<<20),layout);
    bad(3,d[3]^(1u<<20),layout);
    bad(3,d[3]^(3u<<28),image);
    bad(3,d[3]|0x1000,image);
    bad(4,64,image); // one layer over 4 MiB
    bad(4,1u<<16,image);
    bad(5,d[5]|16,image);
    for (unsigned i=0; i<24; ++i) bad(6,d[6]^(1u<<i),layout);
    bad(6,d[6]|(1u<<24),range);
    auto meta = [&](uint64_t address) {
        auto altered = d;
        altered[6] = 0x6b0000 | (W(address>>8)<<24);
        altered[7] = W(address>>16);
        return plan_wave_dcc(altered,true,15);
    };
    const auto base = full.image.address;
    rejects([&]{ meta(0); },range);
    rejects([&]{ meta(base); },range);
    rejects([&]{ meta(base-0x3000); },range);
    rejects([&]{ meta(base+0x3ff000); },range);
    rejects([&]{ meta((1ull<<48)-0x1000); },range);
    check(meta(base-0x4000).keys.address == base-0x4000);
    check(meta(base+0x400000).keys.address == base+0x400000);
}
}
