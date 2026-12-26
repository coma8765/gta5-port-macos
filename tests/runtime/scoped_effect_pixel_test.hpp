#pragma once
#include "scoped_effect_pixel.hpp"
#include "scoped_effect_raster.hpp"

namespace {
void test_scoped_effect_pixel() {
    // Synthetic pixel program: load a float4 through an indirect pointer,
    // multiply interpolated attr0 by that factor and export packed RGBA.
    std::array<uint32_t,24> program{
        0xbefc0302,0xf4041a80,0xfa000000,0xbf8cc07f,
        0xf4080035,0xfa000020,0xbf8cc07f,
        0xc8080000,0xc80c0100,0xc8100200,0xc8140300,
        0xc8090001,0xc80d0101,0xc8110201,0xc8150301,
        0x10040400,0x10060601,0x10080802,0x100a0a03,
        0x5e000702,0x5e020b04,0xf8001c0f,0x100,0xbf810000};
    constexpr uint64_t user=0x1234000000, constants=0x9876000000;
    std::array<float,4> factors{.25f,.5f,.75f,1.f};
    bool truncated=false;
    unsigned loads=0;
    auto input=[&](uint64_t address,size_t count) {
        ++loads;
        if (address==user) {
            check(count==8);
            const auto bytes=std::bit_cast<std::array<uint8_t,8>>(constants);
            return std::vector<uint8_t>(bytes.begin(),bytes.end());
        }
        check(address==constants+32 && count==16);
        const auto bytes=std::bit_cast<std::array<uint8_t,16>>(factors);
        return std::vector<uint8_t>(bytes.begin(),bytes.end()-truncated);
    };
    auto decode=[&] {
        const auto code=std::bit_cast<std::array<uint8_t,sizeof(program)>>(program);
        return scoped_detail::decode_effect_pixel(code,user,input);
    };
    const auto result=decode();
    check(loads==2 && !result.textured && result.factor==factors);
    auto reject=[&] {
        try { decode(); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what())=="unsupported_scoped_effect_pixel");
            return;
        }
        throw std::runtime_error("invalid_effect_pixel_accepted");
    };
    truncated=true;
    reject();
    truncated=false;
    factors[1]=std::numeric_limits<float>::infinity();
    reject();
    factors[1]=.5f;
    program[7]|=0x400; // undeclared second attribute
    reject();
    program[7]&=~0x400u;
    program.back()=0xbf800000;
    reject();

    // A separate sample path consumes attr1.xy and modulates attr0.
    std::vector<uint32_t> sample{
        0xbefc0302,0xf40c0000,0xfa000000,0xbf8cc07f,
        0xbe8a04ff,0x0af00000,0xb0080400,0x92098c8c,0xbeea047e,0xbefe0a7e,
        0xc8180400,0xc81c0500,0xc8190401,0xc81d0501,
        0xf0800f09,0x00400806,0xbefe046a,0xbf8c3f70};
    sample.insert(sample.end(),program.begin()+7,program.begin()+15);
    for (unsigned j=0;j<4;++j) sample.push_back(program[15+j]+0x108);
    sample.insert(sample.end(),program.begin()+19,program.end()-1);
    sample.push_back(0xbf810000);
    const std::array<uint32_t,8> image{17,18,19,20,21,22,23,24};
    auto textured=[&] {
        auto descriptor=[&](uint64_t address,size_t n) {
            check(address==user && n==sizeof(image));
            const auto bytes=std::bit_cast<std::array<uint8_t,32>>(image);
            return std::vector<uint8_t>(bytes.begin(),bytes.end());
        };
        return scoped_detail::decode_effect_pixel(
            {reinterpret_cast<const uint8_t*>(sample.data()),sample.size()*4},user,descriptor);
    };
    const auto sampled=textured();
    check(sampled.textured && sampled.image==image);
    sample[15]++; // invalid UV pair
    try { textured(); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what())=="unsupported_scoped_effect_pixel");
        return;
    }
    throw std::runtime_error("invalid_effect_uv_accepted");
}
}

namespace {
void test_scoped_effect_raster() {
    const auto surface=gpu::rgba_tiles(0x800000,129,3);
    std::vector<uint8_t> pixels(surface.size,64);
    const auto prior=pixels;
    std::map<uint32_t,uint32_t> regs{{0x205,0x100024a},{0x204,0x80000},{0x1e0,0x20010001}};
    std::array<scoped_detail::ScopedEffectVertex,3> corners{};
    for (unsigned i=0;i<3;++i) {
        const float u=i==2, v=i!=0;
        corners[i]={{2*u-1,1-2*v,0,1},{1,1,1,1},{u,v}};
    }
    scoped_detail::EffectPixel pixel;
    pixel.factor={.25f,.5f,.75f,1.f};
    unsigned samples=0;
    std::vector<uint8_t> texture(surface.size);
    auto draw=[&] {
        auto input=[&](uint64_t at,size_t bytes) {
            check(at==0x900000 && bytes==texture.size());
            ++samples;
            return texture;
        };
        scoped_detail::raster_effect(corners,pixel,regs,input,surface,pixels);
    };
    corners[1].position[2]=corners[2].position[2]=-2;
    draw();
    check(pixels==prior);
    corners[1].position[2]=corners[2].position[2]=0;
    auto expected=prior;
    auto color=[&](unsigned x,unsigned y,std::array<uint8_t,4> rgba) {
        std::memcpy(expected.data()+gpu::guest_surface_offset(surface,x,y),rgba.data(),4);
    };
    for (unsigned y=0;y<surface.height;++y)
        for (unsigned x=0;x<surface.width;++x) color(x,y,{64,128,191,255});
    draw();
    check(!samples && pixels==expected);
    // Compare all bytes against an independent texel address calculation.
    // Exercise full tiles, partial columns and rows, and tile rows cut by
    // both depth planes. Nonuniform padding catches over-wide stores.
    auto verify_solid=[&](unsigned width,unsigned height,float top,float bottom,
                           std::array<float,4> factor,std::array<uint8_t,4> rgba) {
        const auto target=gpu::rgba_tiles(0xa00000,width,height);
        std::vector<uint8_t> bytes(target.size);
        for (size_t i=0;i<bytes.size();++i) bytes[i]=uint8_t(i*17+i/256);
        auto reference=bytes;
        auto vertices=corners;
        vertices[0].position[2]=top;
        vertices[1].position[2]=vertices[2].position[2]=bottom;
        for (unsigned y=0;y<height;++y) {
            const double depth=top+(double(bottom)-top)*((y+.5)/height);
            if (depth<0 || depth>1) continue;
            for (unsigned x=0;x<width;++x)
                std::memcpy(reference.data()+gpu::guest_surface_offset(target,x,y),rgba.data(),4);
        }
        auto no_texture=[](uint64_t,size_t) -> std::span<const uint8_t> {
            throw std::logic_error("flat_effect_queried_texture");
        };
        scoped_detail::raster_effect(vertices,{factor},regs,no_texture,target,bytes);
        check(bytes==reference);
    };
    verify_solid(256,128,0,1,{0,0,0,0},{0,0,0,0});
    verify_solid(259,259,1,0,{1,.5f,.25f,.75f},{255,128,64,191});
    verify_solid(131,512,-.5f,1.5f,{.25f,.25f,.25f,.25f},{64,64,64,64});
    verify_solid(257,384,1.25f,-.25f,{.75f,0,1,0},{191,0,255,0});
    // Exercise inclusive pixel centers exactly at z=0 and z=1.
    verify_solid(129,256,-1.f/256,1.f-1.f/256,{0,1,0,.5f},{0,255,0,128});
    verify_solid(129,256,1.f+1.f/256,1.f/256,{0,1,0,.5f},{0,255,0,128});
    // A single opaque texel in a transparent image changes one pixel
    // in the second tile. Preserve the destination and all row padding.
    regs[0x1e0]=0x65010501;
    pixel.textured=true;
    pixel.image={0x9000,0x03800000,32|(2<<14),0x91b00fac,0,0x700000,0,0};
    auto offset=gpu::guest_surface_offset(surface,128,1);
    texture[offset+1]=texture[offset+3]=255;
    color(128,1,{0,128,0,255});
    draw();
    check(samples==1 && pixels==expected);
    corners[2].uv[0]=0;
    try { draw(); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what())=="unsupported_scoped_effect_raster");
        check(samples==1 && pixels==expected);
        return;
    }
    throw std::runtime_error("invalid_effect_rectangle_accepted");
}
}
