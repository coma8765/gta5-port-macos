#pragma once
#include "scoped_bc3.hpp"
#include "scoped_sample_binding.hpp"
#include <algorithm>
#include <cmath>

namespace ps5::runtime::live_profile::scoped_detail {
// AnyPS5 7251c7a8 TextureFormat.cpp and TextureTiling.cpp. SW_4KB_S
// stores 16x16 BC3 blocks per tile. A single mip has no packed tail.
struct Bc3Surface {
    uint64_t address;
    uint32_t width, height, pitch;
    size_t size;

    // TextureDetile.comp standardOffset, 16-byte elements. Inside each
    // tile the block index bits from low to high are YYXXYXYX.
    size_t offset(uint32_t x, uint32_t y) const {
        const size_t tile = (y/64)*pitch + x/64;
        const auto u = x/4, v = y/4;
        const auto block = (v&3) | ((u&3)<<2) | ((v&4)<<2) | ((u&4)<<3) |
                           ((v&8)<<3) | ((u&8)<<4);
        return tile*4096 + block*16;
    }
};

inline Bc3Surface bc3_surface(const SampleBinding& binding) {
    const auto& d = binding.image;
    const uint64_t address = (uint64_t(d[0])<<8) | (uint64_t(d[1]&255)<<40);
    const auto width = 1 + (d[1]>>30) + ((d[2]&4095)<<2);
    const auto height = 1 + (d[2]>>14);
    const auto pitch = (width+63)/64;
    const size_t size = size_t(pitch)*((height+63)/64)*4096;
    // Normalized clamp-to-edge, linear min/mag, zero bias, no extra
    // sampler adjustment. The image has exactly one accessible mip.
    if (binding.sampler != std::array{0x92u,0xfff000u,0x0a500000u,0u} ||
        (d[1] & ~0xc00000ffu) != (173u<<20) || (d[2] & ~0x0fffcfffu) ||
        d[3]!=0x90500fac || d[4] || d[5]!=0x700000 || d[6] || d[7] ||
        !address || (address&4095) || address > (uint64_t{1}<<48)-size)
        throw std::runtime_error("unsupported_scoped_bc3_surface");
    return {address,width,height,pitch,size};
}

inline std::array<float,4> sample_bc3(Bc3Surface image, std::span<const uint8_t> data,
                                      float u, float v) {
    if (data.size()!=image.size || !std::isfinite(u) || !std::isfinite(v))
        throw std::runtime_error("invalid_scoped_bc3_sample");
    struct Axis { uint32_t a,b; float weight; };
    auto axis = [](double value, uint32_t size) {
        const double p = std::clamp(value*size-.5,0.,double(size-1));
        const auto a = uint32_t(p);
        return Axis{a,std::min(a+1,size-1),float(p-a)};
    };
    const auto x = axis(u,image.width), y = axis(v,image.height);
    auto texel = [&](uint32_t col, uint32_t row) {
        return bc3_texel(data.subspan(image.offset(col,row)).first<16>(),col&3,row&3);
    };
    const auto a=texel(x.a,y.a), b=texel(x.b,y.a), c=texel(x.a,y.b), d=texel(x.b,y.b);
    std::array<float,4> result;
    for (unsigned i=0; i<4; ++i)
        result[i]=std::lerp(std::lerp(a[i],b[i],x.weight),std::lerp(c[i],d[i],x.weight),y.weight);
    return result;
}
}
