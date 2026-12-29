#pragma once
#include "scoped_r16_upload.hpp"
#include <stdexcept>
#include <string>
#include <vector>

#include "generated_volume.hpp"
namespace r16_upload_tests {
// Use generated validated plans, including 1x1x1 and 35x34x33 to exercise
// partial groups, physical padding and all three block coordinate strides.
inline void check_metal_upload(const ps5::runtime::live_profile::ScopedR16Upload& plan) {
    using ps5::runtime::live_profile::metal_r16_upload;
    constexpr size_t offset=18;
    std::vector<uint8_t> dense(plan.source.bytes), actual(plan.target.bytes);
    uint32_t state=0x9e3779b9;
    for (auto* data:{&dense,&actual})
        for (auto& byte:*data) {
            state=state*1664525u+1013904223u;
            byte=uint8_t(state>>24);
        }
    auto expected=actual;
    auto reject=[&](std::span<const uint8_t> src, std::span<uint8_t> dst) {
        try { metal_r16_upload(offset,plan,src,dst); }
        catch (const ps5::gpu::Error& e) {
            if (e.offset==offset && std::string_view(e.reason)=="invalid_r16_upload_storage" &&
                actual==expected) return;
            throw;
        }
        throw std::runtime_error("r16_upload_invalid_storage_accepted");
    };
    reject(std::span(dense).subspan(1),actual);
    reject(dense,std::span(actual).subspan(1));
    reject(std::span(actual).first(dense.size()),actual);
    plan.encode(dense,expected);
    metal_r16_upload(offset,plan,dense,actual);
    if (actual!=expected) throw std::runtime_error("r16_upload_metal_mismatch");
}

// Supply the generated volume program from tests/runtime/scoped_shader.cpp.
inline void check_upload(const std::array<uint32_t,52>& volume) {
    using namespace ps5;
    using namespace ps5::runtime::live_profile;
    using W=uint32_t;
    auto check=[](bool ok) { if (!ok) throw std::runtime_error("r16_upload_test"); };
    auto reject=[](auto f,int line=__builtin_LINE()) {
        try { f(); } catch (const gpu::Error&) { return; }
        throw std::runtime_error("r16_upload_accepted_invalid_"+std::to_string(line));
    };
    ScopedDispatchState state{};
    state.offset=18;
    state.threads={8,8,1};
    state.present.fill(true);
    state.resource1=0x402c00c1;
    state.resource2=0xba0;
    state.code=volume;
    std::array<W,23> words{0xc0107600,0x240};
    std::array<W,12> cb{};
    auto set=[&](W x,W y,W z) {
        state.user={0x40000,(11u<<20)|((x-1)<<30),((x-1)>>2)|((y-1)<<14),
            0xa0900004,z-1,0x700000,0,0,0x1000000,2u<<16,x*y*z,0xb004,
            0x2000000,16u<<16,3,0x4dfac};
        std::ranges::copy(state.user,words.begin()+2);
        words[18]=0xc0031500;
        words[19]=(x+7)/8;
        words[20]=(y+7)/8;
        words[21]=z;
        words[22]=0x41;
        cb={x,1,x*y,123,0,0,0,456,x,y,z,789};
    };
    auto plan=[&] { return plan_scoped_r16_upload(words,state,cb); };
    set(35,34,33);
    const auto p=plan();
    check_metal_upload(p);
    check(p.target.bytes==8*65536 && p.source.bytes==2*35*34*33 && p.constants.bytes==48);
    check(p.offset(0,0,0)==0 && p.offset(1,0,0)==2 && p.offset(0,0,1)==4 &&
          p.offset(0,1,0)==8 && p.offset(31,31,31)==65534 &&
          p.offset(32,0,0)==65536 && p.offset(0,32,0)==131072 && p.offset(0,0,32)==262144);
    reject([&]{ (void)p.offset(35,0,0); });
    reject([&]{ (void)p.offset(0,34,0); });
    reject([&]{ (void)p.offset(0,0,33); });
    std::vector<uint8_t> src(p.source.bytes), out(p.target.bytes,0x5a), expected=out;
    for (size_t i=0;i<src.size();++i) src[i]=uint8_t(i*67+3);
    // Independently deinterleave every physical texel. Inactive positions
    // retain their sentinel byte, including the last padded block.
    size_t active=0;
    for (size_t a=0;a<expected.size();a+=2) {
        W x=((a>>1)&1)|((a>>11)&32);
        W y=((a>>3)&1)|((a>>12)&32);
        W z=((a>>2)&1)|((a>>13)&32);
        for (W i=1;i<=4;++i) {
            x|=((a>>(3*i+3))&1)<<i;
            y|=((a>>(3*i+2))&1)<<i;
            z|=((a>>(3*i+1))&1)<<i;
        }
        if (x>=35 || y>=34 || z>=33) continue;
        const size_t from=2*(x+35*(y+34*z));
        expected[a]=src[from];
        expected[a+1]=src[from+1];
        ++active;
    }
    reject([&]{ p.encode(std::span(src).first(src.size()-1),out); });
    reject([&]{ p.encode(src,std::span(out).subspan(1)); });
    reject([&]{ p.encode(std::span(out).first(src.size()),out); });
    check(std::ranges::all_of(out,[](uint8_t v){return v==0x5a;}));
    {
        constexpr uint64_t slot=0x100000;
        auto host=cpu::unicorn();
        host->map(slot,16384,6);
        host->protect_data(slot,16384,6);
        services::ScopedMap owners;
        auto map=[&](uint64_t at,size_t bytes) {
            host->write(slot,std::bit_cast<std::array<uint8_t,8>>(at));
            auto all=[](auto...){return true;};
            check(!owners.map(*host,{.rdi=slot,.rsi=bytes,.rdx=0x32,.rcx=0x10,
                .r8=owners.mapped_bytes()},all,all));
        };
        map(p.source.address,2*65536);
        map(p.constants.address,65536);
        map(p.target.address,p.target.bytes);
        const auto commands=p.constants.address+4096;
        gpu::SubmissionCapture frame{gpu::Origin::live,1,1,0x100,
            {commands,{words.begin(),words.end()}},{},{},{}};
        host->write(commands,std::bit_cast<std::array<uint8_t,sizeof(words)>>(words));
        host->write(p.constants.address,std::bit_cast<std::array<uint8_t,sizeof(cb)>>(cb));
        const std::vector<uint8_t> original(p.target.bytes,0x5a);
        host->write(p.target.address,original);
        auto read=[&]{auto bytes=original;host->read(p.target.address,bytes);return bytes;};
        host->write(p.source.address,src);
        for (auto input : {p.constants,p.source}) {
            for (auto distance : {0u,8u,16u}) {
                ScopedWriteSet journal(*host,owners,frame,input.address-distance);
                ScopedIndexedWork work;
                work.launches.push_back({state,{},{},true});
                try {
                    work.stage(*host,owners,frame,journal,state.offset);
                    check(distance==16);
                } catch (const gpu::Error& e) {
                    check(distance<16 && std::string_view(e.reason)=="agc_descriptor_alias" &&
                          e.address==input.address && e.bytes==input.bytes);
                }
                check(read()==original);
            }
        }
        for (bool stale : {true,false}) {
            host->write(p.source.address,src);
            ScopedWriteSet journal(*host,owners,frame,commands+512);
            ScopedIndexedWork work;
            work.launches.push_back({state,{},{},true});
            work.stage(*host,owners,frame,journal,state.offset);
            check(read()==original);
            auto forwarded=original;
            journal.read_ordered_image(p.target.address,forwarded);
            check(forwarded==expected);
            if (stale) {
                host->write(p.source.address,std::array<uint8_t,1>{0});
                try { journal.commit(); check(false); }
                catch (const std::runtime_error& e) {
                    check(std::string_view(e.what())=="stale_scoped_image_input");
                }
                check(read()==original);
            } else {
                journal.commit();
                check(read()==expected);
            }
        }
    }
    p.encode(src,out);
    check(out==expected && active*2==src.size());

    auto bad=[&](auto mutate,int line=__builtin_LINE()) {
        auto s=state;
        mutate(s);
        auto w=words;
        std::ranges::copy(s.user,w.begin()+2);
        reject([&]{ (void)plan_scoped_r16_upload(w,s,cb); },line);
    };
    bad([](auto& s){s.resource1^=1;});
    bad([](auto& s){s.resource2^=1;});
    bad([](auto& s){s.threads[2]=2;});
    bad([](auto& s){s.offset=SIZE_MAX;});
    for (size_t i=0;i<volume.size();++i) bad([&](auto& s){s.code[i]^=1;});
    for (size_t i=0;i<16;++i) bad([&](auto& s){s.present[i]=false;});
    for (size_t i:{0,1,2,3,4,5,6,7,8,10,11,12,14,15}) bad([&](auto& s){s.user[i]^=(i==1?1u<<20:1u);});
    bad([](auto& s){s.user[9]|=1u<<31;});
    bad([](auto& s){s.user[13]|=1u<<31;});
    bad([](auto& s){s.user[8]=s.user[0]<<8;});
    bad([](auto& s){s.user[12]=s.user[8];});
    bad([](auto& s){s.user[12]=s.user[0]<<8;});
    bad([](auto& s){s.user[8]=0xfffffff0;s.user[9]|=65535;});
    for (size_t i:{0,1,2,4,5,6,8,9,10}) {
        cb[i]^=1;
        reject(plan);
        cb[i]^=1;
    }
    for (auto& w:words) {
        w^=1;
        reject(plan);
        w^=1;
    }
    reject([&]{ (void)plan_scoped_r16_upload(std::span(words).first(22),state,cb); });
    reject([&]{ (void)plan_scoped_r16_upload(words,state,std::span(cb).first(11)); });
    set(512,128,64);
    check(plan().target.bytes==(8u<<20));
    check_metal_upload(plan());
    set(513,128,64);
    reject(plan);
    set(1,1,1);
    const auto single=plan();
    check_metal_upload(single);
    out.assign(single.target.bytes,0x73);
    single.encode(std::array<uint8_t,2>{0xab,0xcd},out);
    check(out[0]==0xab && out[1]==0xcd && out.back()==0x73);
}
}
