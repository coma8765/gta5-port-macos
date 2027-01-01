#pragma once

#include "scoped_effect_pixel_test.hpp"

namespace {
void test_scoped_vertex_reads() {
    using W = uint32_t;
    // Read position by absolute vertex ID and a common color by instance
    // zero. V_CNDMASK overrides green only for primitive-local lane 1.
    constexpr std::array<W,26> vs{
        0xbefc03ff,0x1003,0xbf900009,0xbefe0481,0xf8000941,0,0xbefe0487,
        0xe00c2000,0x80020105,0xe00c2000,0x80030808,0xbe900482,0xbf8c3f70,
        0xd5010009,0x00420903,0xf80008cf,0x04030201,0xf800020f,0x0b0a0908,
        0xf800021f,0x04040404,0xf800022f,0x03030303,0xf800023f,0x04040404,0xbf810000};
    constexpr auto ps = adjusted_pixel_program();
    const auto surface = gpu::rgba_tiles(0x800000,4,4);
    const std::map<W,W> cx{{0x1b3,2},{0x1b4,2},{0x1c2,1},{0x204,0x80000},
                           {0x205,0x1000248},{0x1e0,0x65010504}};
    constexpr std::array<W,6> ids{0,1,2,2,3,1};
    ChainDraw draw{};
    draw.raster={0,0,4,4,0,0,4,4,gpu::BlendMode::disabled,6,0};
    draw.scissor={0,0,4,4};
    draw.vertex_count=8;
    draw.vertex={0x10000,16<<16,4,0x4dfac,0x10040,16<<16,1,0x4dfac};
    draw.input_count=4;
    draw.interpolants={0,1,2,3};
    draw.ids=ids;

    std::array<std::array<float,4>,5> records{{
        {-1,1,0,1},{1,1,0,1},{-1,-1,0,1},{1,-1,0,1},{1,0,0,1}}};
    std::array<uint8_t,16> scratch{};
    std::array<unsigned,5> reads{};
    size_t allowance{};
    auto input = [&](uint64_t at,size_t n) -> std::span<const uint8_t> {
        check(n==16 && at>=0x10000 && at<=0x10040 && !(at&15));
        if (n>allowance) throw std::runtime_error("vertex_read_budget_exhausted");
        allowance-=n;
        const auto i=(at-0x10000)/16;
        ++reads[i];
        std::memcpy(scratch.data(),records[i].data(),n);
        return scratch;
    };
    std::vector<uint8_t> pixels(surface.size);
    uint64_t remaining=4*surface.size;
    auto render = [&](uint8_t red,uint8_t blue) {
        // Twelve loads, but only five distinct ranges per draw.
        allowance=sizeof(records);
        reads.fill(0);
        stage_chain_alpha(cx,draw,std::bit_cast<std::array<uint8_t,sizeof(vs)>>(vs),
            std::bit_cast<std::array<uint8_t,sizeof(ps)>>(ps),input,surface,remaining,
            [&] { return std::span(pixels); });
        check(!allowance && reads==std::array<unsigned,5>{1,1,1,1,1});
        // Vertex 1 contributes green only in the first triangle.
        constexpr uint8_t green[]{32,96,159,0,32,96,0,64,32,0,64,128,0,64,128,191};
        std::vector<uint8_t> expected(surface.size);
        for (unsigned y=0; y<4; ++y) for (unsigned x=0; x<4; ++x) {
            const uint8_t rgba[]{red,green[4*y+x],blue,255};
            std::memcpy(expected.data()+gpu::guest_surface_offset(surface,x,y),rgba,4);
        }
        check(pixels==expected);
    };
    render(255,0);
    records.back()={0,0,1,1};
    render(0,255);

    // A shorter view at the same address is a separate protected read.
    // A failed read must not leave a partial entry behind.
    scoped_detail::VertexReads snapshots;
    unsigned calls=0;
    bool short_read=true;
    auto reader = [&](uint64_t,size_t n) {
        ++calls;
        return std::vector<uint8_t>(n-short_read,uint8_t(calls));
    };
    bool failed=false;
    try { snapshots.read(0x1000,16,reader); }
    catch (const std::runtime_error&) { failed=true; }
    check(failed);
    short_read=false;
    check(snapshots.read(0x1000,16,reader)[0]==2);
    check(snapshots.read(0x1000,4,reader)[0]==3);
    check(snapshots.read(0x1000,16,reader)[0]==2 && calls==3);
    // Once the bounded store fills, unseen ranges still require a read.
    for (unsigned i=0;i<4094;++i) snapshots.read(0x2000+4*i,4,reader);
    snapshots.read(0x10000,4,reader);
    snapshots.read(0x10000,4,reader);
    check(calls==4099 && snapshots.read(0x1000,16,reader)[0]==2);
}
}
