#pragma once

#include "gpu/submission.hpp"
#include "gpu/buffer_view.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <vector>

namespace ps5::runtime::live_profile {
// Verify a GFX10 wave64 block permutation. The three V#s hold a block
// number table, input records and output records. The CB supplies the
// divisor, active block count and first invocation. No indirect pointers.
inline void verify_block_move(std::span<const uint8_t> code, unsigned vgprs, size_t offset) {
    using W = uint32_t;
    auto check = [&](bool valid) {
        if (!valid) throw gpu::Error{"unsupported_block_move_program",offset,0,0,"shader"};
    };
    check(vgprs >= 4 && vgprs <= 256 && code.size()%4 == 0);
    size_t pc = 0;
    auto next = [&] {
        check(pc < code.size()/4 && pc < 128);
        W w;
        std::memcpy(&w,code.data()+4*pc++,4);
        return w;
    };
    auto first = next();
    while ((first & ~63u) == 0xbfa00000 || first >> 16 == 0xbf80) first = next();
    // S_BUFFER_LOAD_DWORDX2 from s[12:15]. The group ID occupies s16.
    const W divisor = (first>>6)&127;
    check((first & ~(127u<<6)) == 0xf4240006 && divisor >= 18 && divisor < 104 &&
          !(divisor&1) && next() == (125u<<25) && next() == 0xbf8cc07f);
    constexpr W zero=128, minus_one=193, vcc=106, exec=126;
    enum Value { unknown, lane, width_f, reciprocal, scaled, estimate, low, high,
        negative, magnitude, correction, down, up, refined, index, quotient, product,
        remainder, plus_carry, corrected, block, mapped, block_start, delta, destination,
        output, x, y, z, w };
    std::array<Value,256> v{lane};
    auto src = [&](W reg, Value want) { check(reg < vgprs && v[reg] == want); };
    auto dst = [&](W reg, Value result) { check(reg < vgprs); v[reg]=result; };
    auto unary = [&](W op, Value from, Value to) {
        const W a=next();
        check((a>>25)==0x3f && ((a>>9)&255)==op);
        if (from == unknown) check((a&511)==divisor);
        else src((a&511)-256,from);
        dst((a>>17)&255,to);
    };
    auto binary = [&](W op, Value a, Value b, Value out) {
        const W inst=next();
        check((inst>>25)==op);
        if (a==unknown) check((inst&511)==zero);
        else src((inst&511)-256,a);
        src((inst>>9)&255,b);
        dst((inst>>17)&255,out);
    };
    auto vop3 = [&](W op, W flags=0) {
        const W a=next(), b=next();
        check((a>>16)==op && ((a>>8)&255)==flags && !(b>>27));
        return std::array<W,4>{a&255,b&511,(b>>9)&511,(b>>18)&511};
    };
    auto multiply = [&](W op, Value a, Value b, Value out) {
        const auto [d,l,r,unused]=vop3(op);
        check(!unused);
        if (a==unknown) check(l==divisor);
        else src(l-256,a);
        src(r-256,b);
        dst(d,out);
    };
    auto compare = [&](W op, W scalar, Value arg) {
        const W inst=next();
        check((inst>>17)==(0x3e00|op) && (inst&511)==scalar);
        src((inst>>9)&255,arg);
    };
    unary(6,unknown,width_f);
    check(next()==((0x11eu<<23)|((vcc+1)<<16)|(134<<8)|16));
    check(next()==(0xf4200006|(vcc<<6)) && next()==((125u<<25)|8) && next()==0xbf8cc07f);
    {
        const auto [d,base,group,local]=vop3(0xd76d);
        check(base==vcc && group==vcc+1);
        src(local-256,lane);
        dst(d,index);
    }
    // Unsigned division lowering: reciprocal estimate, high-half
    // refinement and two carry corrections. The zero divisor selects -1.
    check(next()==(0xbf070000|(divisor<<8)|zero));
    unary(43,width_f,reciprocal);
    check(next()==((0x10bu<<23)|(12<<16)|(zero<<8)|exec));
    const W scale=next();
    check((scale>>25)==8 && (scale&511)==255 && next()==0x4f800000);
    src((scale>>9)&255,reciprocal);
    dst((scale>>17)&255,scaled);
    unary(7,scaled,estimate);
    {
        const auto [d,a,b,c]=vop3(0xd576,vcc);
        check(a==divisor && c==zero && !(d&1));
        src(b-256,estimate);
        dst(d,low); dst(d+1,high);
    }
    compare(197,zero,high);
    binary(0x26,unknown,low,negative);
    binary(1,negative,low,magnitude);
    multiply(0xd56a,magnitude,estimate,correction);
    binary(0x26,estimate,correction,down);
    binary(0x25,estimate,correction,up);
    binary(1,up,down,refined);
    multiply(0xd56a,refined,index,quotient);
    multiply(0xd569,unknown,quotient,product);
    binary(0x26,index,product,remainder);
    const W sdwa=next(), selectors=next();
    check((sdwa>>17)==0x3ec6 && (sdwa&511)==249 && (selectors>>8)==0x06068e);
    src(selectors&255,index); src((sdwa>>9)&255,product);
    compare(195,divisor,remainder);
    check(next()==((0x10fu<<23)|(vcc<<16)|(vcc<<8)|14));
    binary(0x28,unknown,quotient,plus_carry);
    auto select = [&](W op, W flags, W mask, Value a, Value result) {
        const auto [d,l,r,m]=vop3(op,flags);
        check(l==minus_one && m==mask);
        src(r-256,a); dst(d,result);
    };
    select(0xd528,vcc,14,plus_carry,corrected);
    select(0xd501,0,12,corrected,block);
    compare(212,divisor+1,block);
    const W branch=next();
    check(branch>>16==0xbf88);
    const size_t end=pc+(branch&65535);
    auto buffer = [&](W op, W slot, Value address) {
        check(next()==((op<<18)|(2<<12)));
        const W args=next();
        check((args>>16)==((zero<<8)|slot));
        src(args&255,address);
        return (args>>8)&255;
    };
    dst(buffer(0x380c,0,block),mapped);
    const auto data=buffer(0x380e,1,index);
    const std::array lanes{x,y,z,w};
    for (W i=0;i<4;++i) dst(data+i,lanes[i]);
    multiply(0xd569,unknown,block,block_start);
    binary(0x26,unknown,block_start,delta);
    check(next()==0xbf8c3f71);
    multiply(0xd569,unknown,mapped,destination);
    const auto [d,a,b,c]=vop3(0xd76d);
    src(a-256,delta); src(b-256,index); src(c-256,destination);
    dst(d,output);
    check(next()==0xbf8c3f70);
    const auto stored=buffer(0x381e,2,output);
    for (W i=0;i<4;++i) src(stored+i,lanes[i]);
    check(pc==end && next()==0xbf810000);
}

inline constexpr uint32_t block_move_resource2 = (16u<<1) | 0x80u;

struct BlockMove {
    std::array<gpu::BufferRange,4> buffers;
    uint32_t lanes;
    size_t bytes;
};

inline BlockMove block_move_layout(std::span<const uint32_t> words, const auto& state) {
    const size_t at = state.offset;
    auto check = [&](bool valid) {
        if (!valid) throw gpu::Error{"invalid_block_move_layout",at,0,0,"resource"};
    };
    check(at <= words.size() && words.size()-at >= 5 && words[at]==0xc0031500 &&
          words[at+1] && words[at+1] <= (1u<<20)/64 && words[at+2]==1 &&
          words[at+3]==1 && words[at+4]==0x41 && state.resource2==block_move_resource2 &&
          state.threads==std::array<uint32_t,3>{64,1,1} &&
          std::ranges::all_of(state.present,[](bool present){return present;}));
    BlockMove move{{},words[at+1]*64,0};
    for (size_t i=0;i<4;++i) {
        const auto* d=state.user.data()+4*i;
        const uint32_t stride=i ? 16 : 4;
        const uint64_t bytes=uint64_t(stride)*d[2];
        const uint64_t address=d[0] | (uint64_t(d[1]&65535)<<32);
        check(d[1]>>16==stride && d[3]==(i==3 ? 0x4dfac : 0x5204) && address &&
              !(address%4) && bytes && bytes<=gpu::max_submission_bytes-move.bytes &&
              (i!=3 || d[2]==1));
        gpu::check_resource_range(address,bytes);
        for (size_t j=0;j<i;++j) {
            const auto prior=move.buffers[j];
            if (address<prior.address+prior.bytes && prior.address<address+bytes)
                throw gpu::Error{"block_move_alias",at,address,bytes,"resource"};
        }
        move.buffers[i]={address,size_t(bytes)};
        move.bytes+=bytes;
    }
    return move;
}

inline BlockMove bind_block_move(std::span<const uint32_t> words, const auto& state,
                                 std::span<const uint8_t> code) {
    const auto move = block_move_layout(words,state);
    verify_block_move(code,4*(1+(state.resource1&63)),state.offset);
    return move;
}

struct BlockMoveGrid { uint32_t width, first, count; };

// Validate every active block, including partial first and last blocks,
// before giving a Metal thread permission to read or write any record.
inline BlockMoveGrid block_move_grid(size_t offset, uint32_t lanes, std::span<const uint32_t,4> cb,
        std::span<const uint32_t> table, size_t inputs, size_t outputs) {
    auto check = [&](bool valid) {
        if (!valid) throw gpu::Error{"invalid_block_move_bounds",offset,0,0,"resource"};
    };
    const auto width=cb[0], blocks=cb[1], first=cb[2];
    check(width && lanes && lanes<=UINT32_MAX-first);
    const uint64_t end=std::min<uint64_t>(uint64_t(width)*blocks,first+lanes);
    if (end<=first) return {width,first,0};
    check(end<=inputs && (end-1)/width<table.size());
    std::vector<bool> used((outputs+width-1)/width);
    for (size_t block=first/width;block<=(end-1)/width;++block) {
        const auto dst=table[block];
        const auto count=std::min<uint64_t>(width,end-block*width);
        check(dst<used.size() && uint64_t(dst)*width+count<=outputs);
        if (used[dst]) throw gpu::Error{"block_move_collision",offset,0,0,"resource"};
        used[dst]=true;
    }
    return {width,first,uint32_t(end-first)};
}

void metal_block_move(size_t offset, uint32_t lanes, std::span<const uint32_t,4> cb,
                      std::span<const uint32_t> table,
                      std::span<const uint8_t> source, std::span<uint8_t> output);
}
