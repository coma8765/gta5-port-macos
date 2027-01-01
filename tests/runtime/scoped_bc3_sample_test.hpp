#pragma once
#include "scoped_chain_effect.hpp"
#include "scoped_sample_pixel_test.hpp"

namespace {
void test_bc3_sample_draw() {
    using W = uint32_t;
    using namespace scoped_detail;
    // 65 x 65 texels, including three partial 64 x 64 tiles.
    SampleBinding binding{{0x92,0xfff000,0x0a500000,0},
        {0x9000,173u<<20,16|(64<<14),0x90500fac,0,0x700000,0,0}};
    const auto image=bc3_surface(binding);
    check(image.size==16384 && image.width==65 && image.height==65 && image.pitch==2);
    check(image.offset(4,0)==64 && image.offset(0,4)==16);
    check(image.offset(16,0)==512 && image.offset(0,16)==256);
    check(image.offset(32,0)==2048 && image.offset(0,32)==1024);
    std::vector<uint8_t> texture(image.size);
    auto block=[&](size_t at,uint16_t color) {
        texture[at]=255;
        std::memcpy(texture.data()+at+8,&color,2);
    };
    block(0,0xf800);
    block(4080,0xf800);
    block(4096+16+32+256+1024,0x07e0);
    block(8192+64+128+512+2048,0x001f);
    block(12288,0xffff);
    using Color=std::array<float,4>;
    check(sample_bc3(image,texture,-1,-2)==Color{1,0,0,1});
    check(sample_bc3(image,texture,2,3)==Color{1,1,1,1});
    const auto border=sample_bc3(image,texture,64.f/65,64.f/65);
    for (unsigned i=0;i<3;++i) check(std::abs(border[i]-.5f)<1e-5f);
    check(border[3]==1);

    // Alias the scratch provider across descriptors, vertex data and
    // compressed blocks. Only the final texture read survives the draw.
    std::array<W,20> vs{
        0xbefc03ff,0x1003,0xbf900009,0xbefe0481,0xf8000941,0,0xbefe0487,
        0xe00c2000,0x80020105,0xe00c2000,0x80030805,0x7e0c0301,0x7e0e0302,
        0xf80008cf,0x04030201,0xf800020f,0x0b0a0908,0xf8000213,0x00000706,0xbf810000};
    // UV follows clip XY. Pixel (0,0) clamps U to zero. Pixel (2,0)
    // interpolates U=0.25 across two blocks. Both sample V=0.75.
    block(1280,0xf800);
    block(1280+512,0x07e0);
    block(1280+192,0x07e0);
    const auto ps=sample_pixel_program();
    const auto surface=gpu::rgba_tiles(0x800000,4,4);
    std::map<W,W> cx{{0x1b3,2},{0x1b4,2},{0x1c2,1},{0x204,0x80000},
                     {0x205,0x1000248},{0x1e0,0x65010504}};
    ChainDraw draw{};
    draw.raster={0,0,4,4,0,0,4,4,gpu::BlendMode::disabled,3,0};
    draw.scissor={0,0,4,4};
    draw.vertex_count=8;
    draw.vertex={0x10000,16<<16,3,0x4dfac,0x20000,16<<16,3,0x4dfac};
    draw.pixel_count=5;
    draw.pixel={0x30000,0,0x40000,0,1};
    draw.input_count=2;
    draw.interpolants[1]=1;
    const std::array<W,3> ids{0,2,1};
    draw.ids=ids;
    const std::array<W,4> buffer{0x50000,16<<16,2,5<<12};
    const std::array<Color,3> positions{{{-1,1,0,1},{1,1,0,1},{-1,-1,0,1}}};
    const Color color{0,1,0,.5f};
    std::vector<uint8_t> scratch,pixels(surface.size);
    unsigned writes=0;
    bool truncated=false;
    auto read=[&](uint64_t at,size_t n) -> std::span<const uint8_t> {
        scratch.resize(n);
        auto copy=[&](const auto& value) {
            check(n==sizeof(value));
            std::memcpy(scratch.data(),value.data(),n);
        };
        if (at==0x30000) copy(buffer);
        else if (at==0x50010) copy(binding.sampler);
        else if (at==0x40040) copy(binding.image);
        else if (at==0x900000) {
            check(n==texture.size());
            scratch=texture;
            if (truncated) scratch.pop_back();
        } else if (at>=0x10000 && at<0x10030) copy(positions[(at-0x10000)/16]);
        else {
            check(at>=0x20000 && at<0x20030);
            copy(color);
        }
        return scratch;
    };
    uint64_t remaining=surface.size;
    auto run=[&] {
        remaining=surface.size;
        stage_chain_alpha(cx,draw,std::bit_cast<std::array<uint8_t,sizeof(vs)>>(vs),
            std::bit_cast<std::array<uint8_t,sizeof(ps)>>(ps),read,surface,remaining,
            [&] { ++writes; return std::span(pixels); });
    };
    run();
    const auto offset=gpu::guest_surface_offset(surface,0,0);
    check(writes==1 && pixels[offset]==128 && !pixels[offset+1] && pixels[offset+3]==128);
    const auto green=gpu::guest_surface_offset(surface,2,0);
    check(!pixels[green] && pixels[green+1]==128 && pixels[green+3]==128);
    auto reject=[&](W& field,W value) {
        const auto saved=field;
        field=value;
        bool failed=false;
        try { run(); } catch (const std::runtime_error&) { failed=true; }
        field=saved;
        check(failed && writes==1);
    };
    reject(binding.image[0],0x8000); // active target
    reject(binding.image[1],174u<<20); // sRGB
    reject(binding.image[3],0x90510fac); // extra mip
    reject(binding.image[3],0x91b00fac); // wrong tile
    reject(binding.sampler[0],0); // repeat
    reject(binding.sampler[2],0x0a000000); // nearest
    truncated=true;
    reject(binding.image[0],0x9000);
}
}
