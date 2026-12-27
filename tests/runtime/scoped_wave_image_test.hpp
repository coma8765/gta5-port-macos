#pragma once
#include "scoped_wave_image.hpp"

namespace {
void test_wave_image() {
    using ps5::runtime::live_profile::ScopedWaveImage;
    using W = uint32_t;
    using Descriptor = std::array<W,8>;
    auto descriptor = [](W format, W type, W tile, W width, W height, W depth, W select=0xfac) {
        return Descriptor{0x10000,(format<<20) | ((width-1)<<30) | 1,
                          ((width-1)>>2) | ((height-1)<<14),(type<<28) | (tile<<20) | select,
                          depth-1,0x700000,0,0};
    };
    auto rejects = [](auto action) {
        try { action(); }
        catch (const std::runtime_error& error) {
            check(std::string_view(error.what())=="unsupported_scoped_wave_image");
            return;
        }
        throw std::runtime_error("invalid_wave_image_accepted");
    };
    const auto rg = descriptor(29,9,0,3,2,65,0x22c); // explicit 2D pitch, in elements
    ScopedWaveImage image(rg,false,15);
    check(image.bytes==1024 && image.address==0x10001000000ull);
    std::vector<uint8_t> memory(image.bytes,0x55);
    const W pair = 0x80000001; // smallest half subnormal and negative zero
    std::memcpy(memory.data()+512+8,&pair,4);
    const auto original = memory;
    std::array<W,4> out{};
    image.access(memory,std::array{2u,1u},out);
    check(out==std::array<W,4>{0x33800000,0x80000000,0,0x3f800000});
    image.access(memory,std::array{UINT32_MAX,1u},out);
    check(out==std::array<W,4>{} && memory==original);
    std::array<W,2> dense{};
    ScopedWaveImage(rg,false,10).access(memory,std::array{2u,1u},dense);
    check(dense==std::array<W,2>{0x80000000,0x3f800000});
    rejects([&] {image.access(memory,std::array{2u,1u},dense);});
    rejects([&] {image.access(std::span(memory).subspan(1),std::array{2u,1u},out);});
    rejects([&] {image.access(memory,std::array{2u,1u,0u},out);});

    // In the fourth thin tile, the high Y bit participates in R64KBX
    // bank selection. X=1, Y=1 within that tile contributes 0x18.
    auto thin=descriptor(71,9,0x1b,130,66,1);
    thin[0]|=3;
    ScopedWaveImage tiled(thin,false,3);
    check(tiled.bytes==4*65536 && tiled.address==image.address);
    memory.assign(tiled.bytes,0);
    const W texel=0x7e013c00;
    std::memcpy(memory.data()+3*65536+(0x818^0x300),&texel,4);
    tiled.access(memory,std::array{129u,65u},dense);
    check(dense==std::array<W,2>{0x3f800000,0x7fc02000});

    // Only the target element changes. One extra invocation in each
    // dimension must neither wrap around nor overwrite row padding.
    std::array<W,4> values{0x3f800000,0x3f000000,0,0x3f800000};
    auto write = [&](W format, W select, uint64_t encoded, size_t size) {
        auto d=descriptor(format,10,0,3,2,2,select);
        d[5]|=1;
        const ScopedWaveImage volume(d,true,15);
        check(volume.bytes==1024 && volume.texel_index(std::array{2u,1u,1u})==11);
        rejects([&] {volume.texel_index(std::array{0u,0u,2u});});
        memory.assign(volume.bytes,0xa5);
        auto expected=memory;
        std::memcpy(expected.data()+768+2*size,&encoded,size);
        volume.access(memory,std::array{2u,1u,1u},values);
        volume.access(memory,std::array{3u,0u,0u},values);
        volume.access(memory,std::array{0u,2u,0u},values);
        volume.access(memory,std::array{0u,0u,2u},values);
        check(memory==expected);
    };
    write(56,0xf2e,0xffff8000,4);
    write(50,0xfac,0xc00803ff,4);
    write(36,0xfac,0x1c03c0,4);
    write(36,0x3ac,0x1c03c0,4);
    write(65,0xfac,0xffff00008000ffffull,8);
    write(71,0xfac,0x3c00000038003c00ull,8);

    // Standard 4 KiB volumes have no base XOR. Check the exact
    // component order within a block and the row/slab transitions.
    for (W format : {56,71}) {
        const bool wide = format==71;
        const W bh = wide ? 8 : 16;
        auto d=descriptor(format,10,5,17,bh+1,9);
        d[0]+=0x30; // a 4 KiB base within a 64 KiB region
        const ScopedWaveImage volume(d,true,15);
        check(volume.address==image.address+0x3000 && volume.bytes==12*4096);
        memory.assign(volume.bytes,0xab);
        auto expected=memory;
        const uint64_t pixel = wide ? 0x3c00000038003c00ull : 0xff0080ff;
        auto point = [&](W x, W y, W z, size_t at) {
            volume.access(memory,std::array{x,y,z},values);
            std::memcpy(expected.data()+at,&pixel,wide ? 8 : 4);
        };
        point(1,0,0,wide ? 8 : 4);
        point(0,1,0,wide ? 32 : 8);
        point(0,0,1,16);
        point(2,0,0,64);
        point(0,2,0,wide ? 256 : 32);
        point(0,0,2,128);
        point(4,0,0,512);
        point(0,4,0,wide ? 2048 : 256);
        point(0,0,4,1024);
        if (!wide) point(0,8,0,2048);
        point(7,bh-1,7,4096-(wide ? 8 : 4));
        point(8,0,0,4096);
        point(0,bh,0,3*4096);
        point(0,0,8,6*4096);
        point(16,bh,8,11*4096);
        volume.access(memory,std::array{17u,bh,8u},values);
        volume.access(memory,std::array{16u,bh+1,8u},values);
        volume.access(memory,std::array{16u,bh,9u},values);
        check(memory==expected);
    }
    rejects([&] {ScopedWaveImage view(descriptor(71,9,5,8,8,1),false,3);});
    rejects([&] {ScopedWaveImage view(descriptor(71,10,5,129,64,64),true,15);});

    // Exercise different block rows, columns and slabs. Distinct active
    // coordinates cannot alias. Unused bytes retain their initialization.
    for (W tile : {5,0x19,0x1a,0x1b}) for (W format : {56,71}) {
        const ScopedWaveImage volume(descriptor(format,10,tile,35,34,18),true,15);
        memory.assign(volume.bytes,0);
        std::array<W,4> white{0x3f800000,0x3f800000,0x3f800000,0x3f800000};
        volume.access(memory,std::array{0u,0u,1u},white);
        const size_t layer=tile==0x1b ? 65536+2048 : tile==0x1a ? 32 : 16;
        check(memory[layer]==(format==56 ? 0xff : 0) && memory[layer+1]==(format==56 ? 0xff : 0x3c));
        for (W z=0;z<18;++z)
            for (W y=0;y<34;++y)
                for (W x=0;x<35;++x)
                    volume.access(memory,std::array{x,y,z},white);
        check(std::ranges::count(memory,format==56 ? 0xff : 0x3c)==35*34*18*4);
    }

    for (auto [index,bits] : {std::pair{1,0x20000000u},{2,0x1000u},{3,0x1000u},
                              {3,6u},{4,0x10000u},{5,0x10u},{6,1u},{7,1u}}) {
        auto invalid=rg;
        invalid[index]^=bits;
        rejects([&] {ScopedWaveImage view(invalid,false,3);});
    }
    rejects([&] {ScopedWaveImage view(rg,true,15);});
    rejects([&] {ScopedWaveImage view(rg,false,0);});
    rejects([&] {ScopedWaveImage view(descriptor(56,10,0,2,2,2),true,7);});
    rejects([&] {ScopedWaveImage view(descriptor(56,10,0,1024,1024,2),true,15);});
    auto overflow=descriptor(56,9,0,3,2,1);
    overflow[0]=UINT32_MAX;
    overflow[1]|=255;
    rejects([&] {ScopedWaveImage view(overflow,false,3);});
}
}
