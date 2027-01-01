#pragma once

#include "scoped_bc3.hpp"
#include <cmath>

namespace {
void test_scoped_bc3() {
    using scoped_detail::bc3_texel;
    // RGB565 endpoints (1,2,3) and (27,55,29). Each row rotates the
    // four selectors. Alpha codes span all six bytes in a different order.
    std::array<uint8_t,16> block{
        255,0,0x88,0xc6,0xfa,0x10,0x9d,0xf5,
        0x43,0x08,0xfd,0xde,0xe4,0x39,0x4e,0x93};
    constexpr std::array<std::array<float,3>,4> colors{{
        {1.f/31,2.f/63,3.f/31}, {27.f/31,55.f/63,29.f/31},
        {29.f/93,59.f/189,35.f/93}, {55.f/93,112.f/189,61.f/93}}};
    constexpr std::array<unsigned,16> codes{0,1,2,3,4,5,6,7,0,2,4,6,1,3,5,7};
    auto verify = [&](std::array<float,8> alpha) {
        for (unsigned y=0; y<4; ++y) for (unsigned x=0; x<4; ++x) {
            const auto value = bc3_texel(block,x,y);
            for (unsigned i=0; i<3; ++i)
                check(std::abs(value[i]-colors[(x+y)%4][i]) < 1e-6f);
            check(std::abs(value[3]-alpha[codes[4*y+x]]) < 1e-6f);
        }
    };
    verify({1,0,6.f/7,5.f/7,4.f/7,3.f/7,2.f/7,1.f/7});
    block[0]=10;
    block[1]=213;
    verify({10.f/255,213.f/255,253.f/1275,456.f/1275,659.f/1275,862.f/1275,0,1});
    block[1]=10;
    check(bc3_texel(block,2,1)[3]==0 && bc3_texel(block,3,3)[3]==1);
    auto reject = [&](unsigned x,unsigned y) {
        try { bc3_texel(block,x,y); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("invalid_bc3_coordinate_accepted");
    };
    reject(4,0);
    reject(0,4);
}
}
