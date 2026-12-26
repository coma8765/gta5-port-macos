#pragma once
#include "scoped_chain_draw.hpp"

namespace {
void test_scoped_triangle() {
    // Synthetic programs: load one float4 per vertex, and use the first
    // vertex's position as a flat color with a reversed channel order.
    constexpr auto mov=[](unsigned dst,unsigned src) {return 0xbe800300u | dst<<16 | src;};
    constexpr auto alu=[](unsigned op,unsigned dst,unsigned a,unsigned b) {
        return op<<23 | dst<<16 | b<<8 | a;
    };
    constexpr uint64_t address=0x1234567800;
    auto vs=std::array{
        mov(124,255),0x1003u,0xbf900009u, // request 1 primitive, 3 vertices
        mov(126,129),mov(127,128),0xf8000941u,0u,
        mov(126,135),
        alu(0x11f,0,8,132),alu(0x10e,1,1,255),65535u,alu(0x110,1,1,255),65536u,
        mov(2,176),mov(3,255),0x30005004u,
        0xd569000au,(261u<<9)|144u, // v10 = vertex id * 16
        0xe0381000u,0x80000c0au,   // float4 into v[12:15]
        0xf80008cfu,0x0f0e0d0cu,
        0xf800020fu,0x0f0e0d0cu,
        0xbf810000u};
    constexpr auto interp=[](unsigned dst,unsigned channel) {
        return 0xc8020002u | dst<<18 | channel<<8;
    };
    constexpr auto pack=[](unsigned dst,unsigned lo,unsigned hi) {
        return 0x5e000100u | dst<<17 | hi<<9 | lo;
    };
    auto ps=std::array{mov(124,2),interp(4,3),interp(5,2),interp(6,1),interp(7,0),
                       pack(8,4,5),pack(9,6,7),0xf8001c0fu,0x0908u,0xbf810000u};
    std::array<std::array<float,4>,3> values{{{.5f,.25f,.75f,1},{0,0,1,1},{1,0,0,1}}};
    auto bytes=[](const auto& words) {
        return std::span(reinterpret_cast<const uint8_t*>(words.data()),sizeof(words));
    };
    auto run=[&] {return run_scoped_chain_shader(bytes(vs),bytes(ps),bytes(values),address);};
    auto first=run();
    check(first.position==values && first.rgba==0x8040bfff);
    values[0][0]=0.49999f; // truncating the FP16 conversion changes the UNORM result
    check(run().rgba==0x7f40bfff);
    auto reject=[&](auto& field,auto value) {
        const auto saved=field;
        field=value;
        bool refused=false;
        try { run(); }
        catch (const std::runtime_error& e) { refused=e.what()==std::string_view("unsupported_scoped_chain_shader"); }
        field=saved;
        check(refused);
    };
    reject(values[2][2],std::numeric_limits<float>::infinity());
    reject(vs[8],alu(0x11f,0,8,133)); // wrong descriptor base
    reject(vs[17],(261u<<9)|160u); // last lane outside the bound stream
    reject(vs.back(),0xbf800000u); // missing END
    reject(ps[1],interp(4,0)|0x400u); // unbound attribute

    constexpr uint32_t size=137;
    const auto surface=gpu::rgba_tiles(0x800000,size,size);
    auto raster=[&](float extent,bool reverse) {
        ScopedChainTriangle triangle{{{{-1,1,0,1},{extent,1,0,1},{-1,-extent,0,1}}},0x98765432};
        if (reverse) std::swap(triangle.position[1],triangle.position[2]);
        std::vector<uint8_t> guest(surface.size,0xa5);
        auto expected=guest;
        for (uint32_t y=0;y<size;++y)
            for (uint32_t x=0;x<size;++x)
                if (extent==3 || x+y+1<size)
                    std::memcpy(expected.data()+gpu::guest_surface_offset(surface,x,y),&triangle.rgba,4);
        std::vector<uint8_t> first_pass;
        raster_scoped_triangle(triangle,surface,first_pass,guest);
        check(first_pass==expected);
        raster_scoped_triangle(triangle,surface,guest);
        check(guest==expected); // includes tile padding and uncovered texels
    };
    // Nonuniform originals expose accidental padding, tile or row swaps.
    for (float extent : {-1.f, 1.f, 3.f}) {
        const auto wide = gpu::rgba_tiles(0x800000,385,259);
        std::vector<uint8_t> original(wide.size), first_pass;
        for (size_t i=0;i<original.size();++i) original[i]=uint8_t((i>>16) ^ i);
        auto reference = original;
        ScopedChainTriangle triangle{{{{-1,1,0,1},{extent,1,0,1},{-1,-extent,0,1}}},0x11223344};
        raster_scoped_triangle(triangle,wide,reference);
        raster_scoped_triangle(triangle,wide,first_pass,original);
        check(first_pass==reference);
        triangle.position[1][0]=1;
        triangle.rgba=0xaabbccdd;
        raster_scoped_triangle(triangle,wide,reference);
        raster_scoped_triangle(triangle,wide,first_pass);
        check(first_pass==reference);
    }
    // Complementary triangles sharing a diagonal through pixel centers.
    // Draw in both orders to detect double hits, cracks and padding writes.
    auto shared_edge = [&](bool reverse) {
        ScopedChainTriangle a{{{{-1,1,0,1},{1,1,0,1},{-1,-1,0,1}}},0x10203040};
        ScopedChainTriangle b{{{{1,-1,0,1},{-1,-1,0,1},{1,1,0,1}}},0x50607080};
        std::vector<uint8_t> guest(surface.size,0xa5);
        auto expected=guest;
        for (uint32_t y=0;y<size;++y)
            for (uint32_t x=0;x<size;++x) {
                const auto color = x+y+1<size ? a.rgba : b.rgba;
                std::memcpy(expected.data()+gpu::guest_surface_offset(surface,x,y),&color,4);
            }
        if (reverse) std::swap(a,b);
        raster_scoped_triangle(a,surface,guest);
        raster_scoped_triangle(b,surface,guest);
        check(guest==expected);
    };
    for (bool reverse : {false,true}) {
        raster(3,reverse);
        raster(1,reverse);
        shared_edge(reverse);
    }
}
}
