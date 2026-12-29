#pragma once
#include "scoped_capture.hpp"
#include "gpu/scalar_views.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

namespace ps5::runtime::live_profile {

// A verified direct bank. The caller resolves the registered entry point,
// verifies its exact instructions, SH provenance, zero group origin and
// command boundaries, and owns all mapping, alias and journal checks.
class ScopedR16Upload {
    using W = uint32_t;
    using R = gpu::BufferRange;
    ScopedR16Upload(R src, R cb, R dst, W w, W h, W d)
        : source(src), constants(cb), target(dst), width(w), height(h), depth(d) {}
public:
    const R source, constants, target;
    const W width, height, depth;

    friend ScopedR16Upload plan_scoped_r16_upload(std::span<const W>,
        const ScopedDispatchState&,std::span<const W>);

    // AnyPS5 7251c7a8 TextureSwizzleEquations.hpp (0x109,2) and
    // TextureDetile.comp, SW_64KB_S thick blocks of 32x32x32 R16 texels.
    size_t offset(W x,W y,W z) const {
        if (x>=width || y>=height || z>=depth)
            throw gpu::Error{"invalid_r16_upload_coordinate",0};
        W within=((x&1)<<1)|((z&1)<<2)|((y&1)<<3);
        for (W i=1;i<=4;++i) {
            const W triple=((z>>i)&1)|(((y>>i)&1)<<1)|(((x>>i)&1)<<2);
            within|=triple<<(3*i+1);
        }
        const size_t row=size_t(z/32)*((height+31)/32)+y/32;
        return (row*((width+31)/32)+x/32)*65536+within;
    }

    // The recognized program uses an unmodified FORMAT_X read for each
    // channel. TextureFormat.cpp format 11 is R16_UINT, so only X survives.
    // YZW have no consumers or side effects. Elide them entirely, including
    // their guarded out-of-range tail loads. Never extend the source range.
    // The destination is a private snapshot, including all physical padding.
    void encode(std::span<const uint8_t> dense,std::span<uint8_t> existing) const {
        const auto a=reinterpret_cast<uintptr_t>(dense.data());
        const auto b=reinterpret_cast<uintptr_t>(existing.data());
        if (dense.size()!=source.bytes || existing.size()!=target.bytes ||
            (a<=b ? b-a<dense.size() : a-b<existing.size()))
            throw gpu::Error{"invalid_r16_upload_storage",0};
        size_t in=0;
        for (W z=0;z<depth;++z)
            for (W y=0;y<height;++y)
                for (W x=0;x<width;++x) {
                    const size_t out=offset(x,y,z);
                    existing[out]=dense[in++];
                    existing[out+1]=dense[in++];
                }
    }
};

// CB word 3 is not loaded. Assemble words 0..2, 4..7 and 8..11 from
// ordered snapshots. The declared range, including the gap, is protected.
inline ScopedR16Upload plan_scoped_r16_upload(std::span<const uint32_t> words,
        const ScopedDispatchState& state,std::span<const uint32_t> cb) {
    using W=uint32_t;
    using R=gpu::BufferRange;
    const auto at=state.offset;
    auto require=[&](bool ok) {
        if (!ok) throw gpu::Error{"invalid_r16_upload_layout",at,0,0,"resource"};
    };
    const auto u=std::span(state.user);
    require(at>=18 && at<=words.size() && words.size()-at>=5 &&
            words[at-18]==0xc0107600 && words[at-17]==0x240 &&
            std::ranges::equal(u,words.subspan(at-16,16)) &&
            words[at]==0xc0031500 && words[at+4]==0x41 &&
            state.threads==std::array<W,3>{8,8,1} && state.resource1==0x402c00c1 &&
            state.resource2==0xba0 && std::ranges::all_of(state.present,[](bool v){return v;}) &&
            decode_scoped_extra(state.code)==ScopedExtraKernel::volume);

    // One level, no swizzle/XOR, no DCC. Bound both the padded footprint
    // and active work independently of the small PS5S diagnostic budget.
    require((u[1]&~0xc00000ffu)==(11u<<20) && !(u[2]&~0x0fffcfffu) &&
            u[3]==0xa0900004 && u[4]<=0x1fff && u[5]==0x700000 && !u[6] && !u[7]);
    const W x=1+(u[1]>>30)+4*(u[2]&4095), y=1+(u[2]>>14), z=1+u[4];
    const uint64_t dst=(uint64_t(u[0])<<8)|(uint64_t(u[1]&255)<<40);
    const uint64_t voxels=uint64_t(x)*y*z;
    const uint64_t tiles=uint64_t((x+31)/32)*((y+31)/32)*((z+31)/32);
    require(dst && !(dst%65536) && x<=2048 && y<=2048 && z<=2048 && tiles<=128 &&
            words[at+1]==(x+7)/8 && words[at+2]==(y+7)/8 && words[at+3]==z &&
            uint64_t(words[at+1])*words[at+2]*z<=65536);
    const uint64_t src=u[8]|(uint64_t(u[9]&65535)<<32);
    require(src && !(src%2) && u[9]>>16==2 && u[10]==voxels && u[11]==0xb004);
    const gpu::Float4Buffer constants(u.subspan<12,4>(),3);
    require(cb.size()==12 && cb[0]==x && cb[1]==1 && cb[2]==x*y &&
            !cb[4] && !cb[5] && !cb[6] && cb[8]==x && cb[9]==y && cb[10]==z);

    const R input{src,size_t(voxels*2)}, table{constants.address(),constants.size_bytes()};
    const R output{dst,size_t(tiles*65536)};
    for (auto r:{input,table,output}) gpu::check_resource_range(r.address,r.bytes);
    auto disjoint=[](R a,R b) {
        return a.address+a.bytes<=b.address || b.address+b.bytes<=a.address;
    };
    require(disjoint(input,output) && disjoint(input,table) && disjoint(table,output));
    return {input,table,output,x,y,z};
}

void metal_r16_upload(size_t offset, const ScopedR16Upload& plan,
                      std::span<const uint8_t> dense, std::span<uint8_t> existing);
}
