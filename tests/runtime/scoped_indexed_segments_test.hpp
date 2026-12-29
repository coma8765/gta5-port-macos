#pragma once
#include "scoped_indexed_segments.hpp"

namespace {
void indexed_segments_test() {
    using W=uint32_t;
    constexpr W slot=0x100000, base=0x2400000, child=base+32768, packet=base+1024;
    auto engine=cpu::unicorn();
    engine->map(slot,16384,6);
    engine->protect_data(slot,16384,6);
    engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(uint64_t(base)));
    services::ScopedMap mappings;
    auto all=[](auto...){return true;};
    check(!mappings.map(*engine,{.rdi=slot,.rsi=65536,.rdx=0x32,.rcx=0x10},all,all));
    auto write=[&](W address,const std::vector<W>& words) {
        engine->write(address,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
    };
    auto link=[](W addr,W count) {
        return std::vector<W>{0xc0002f00,1,0xc00c3f00,1,0x8000,0,0,0,0,0,addr,0,count,0,0,0};
    };
    auto open=[&](std::vector<W> words) {
        write(base,words);
        gpu::SubmissionCapture c{gpu::Origin::live,1,1,0x100,{base,words},{},{},{}};
        return IndexedCommandChain::capture(*engine,mappings,c,packet);
    };
    auto reject=[](std::string_view reason,auto action) {
        try { action(); }
        catch (const gpu::Error& e) { check(reason==e.reason); return; }
        check(false);
    };
    // Retiring a restored barrier must update only the physical child.
    // A stale user write invalidates all staged output before publication.
    {
        constexpr W scratch=child+16;
        std::vector<W> tail{
            0xc0017600,12,3,
            0xc0081000,0,0,0,0,0,0,0,0,0,
            0xc0055000,0x40000000,0,0,scratch,0,4,
            0xc0064900,0x514,0x20000000,scratch,0,1,0,0,
            0xc0027904,0x342,0xc8010000,scratch,
            0xc0053c00,0x13,scratch,0,1,UINT32_MAX,0x19,
            0xc0017904,0x342,0xc8000000,
            0xc0065800,0x7fc0,0xfffffffe,0xff,1,0,0x19,0x103e0,
            0xc0064900,0x528,0x60000000,base+2048,0,0,0,0,
            0xc0064900,0x528,0x40000000,base+2056,0,31,0,0};
        auto words=link(child,tail.size());
        words.insert(words.begin()+2,{0xc0004600,0x407,0xc0004600,0x410,
                                      0xc0004600,0x2e,0xc0004600,0x2c});
        write(child,tail);
        write(packet,{base,0,W(words.size()),0});
        services::ScopedShader shaders;
        services::ScopedVm vm;
        auto inventory=IndexedLiveInventory::capture(*engine,mappings,shaders,
            {gpu::Origin::live,1,1,0x100,{base,words}},packet,vm,true,0,0,all,open(words));
        check(inventory.chain()->address(13,47)==child+12);
        auto read=[&] {
            std::array<uint8_t,4> bytes{};
            engine->read(scratch,bytes);
            return std::bit_cast<W>(bytes);
        };
        ScopedWriteSet stale(*engine,mappings,inventory,packet,&vm,all);
        stale.stage_scratch(13,scratch,1);
        write(child+8,{4});
        reject("stale_indexed_segment",[&]{stale.commit();});
        check(read()==0);
        write(child+8,{3});
        ScopedWriteSet good(*engine,mappings,inventory,packet,&vm,all);
        good.stage_scratch(13,scratch,1);
        check(read()==0);
        good.commit();
        check(read()==1);
    }
    check(!open({0xc0002f00,1}));
    auto fake=link(child,2);
    fake[0]=0xc00e1000; // The apparent branch is only payload.
    check(!open(fake));
    const auto root=link(child,16);
    const auto next=link(child+1024,2);
    write(child,next);
    write(child+1024,{0xc0002f00,3});
    const auto chain=open(root);
    check(chain && chain->commands().words==std::vector<W>{0xc0002f00,1,0xc0002f00,1,0xc0002f00,3});
    check(chain->address(0,2)==base && chain->address(2,2)==child && chain->address(5,1)==child+1028);
    check(chain->overlaps(base+12,4) && chain->overlaps(child-4,8) && !chain->overlaps(child-4,4));
    reject("invalid_indexed_segment_span",[&]{chain->address(1,2);});
    write(child+1024,{0xc0002f00,4});
    reject("stale_indexed_segment",[&]{chain->verify(*engine,mappings,packet);});
    write(child+1024,{0xc0002f00,3});
    write(base+12,{0});
    reject("stale_indexed_segment",[&]{chain->verify(*engine,mappings,packet);});
    for (auto i : {3,6,7,8,9,12,13,14,15}) {
        auto bad=root;
        bad[i]=i==12 ? 0 : 2;
        reject("invalid_indexed_segment",[&]{open(bad);});
    }
    reject("invalid_indexed_segment_range",[&]{open(link(base+4,4));});
    reject("invalid_indexed_segment_range",[&]{open(link(child+1,2));});
    reject("invalid_indexed_segment_range",[&]{auto high=root;high[11]=65536;open(high);});
    reject("agc_descriptor_alias",[&]{open(link(packet-4,2));});
    reject("indexed_segment_limit",[&]{open(link(child,gpu::max_submission_words));});
    reject("unreadable_indexed_segment",[&]{open(link(base+65536,2));});
    // A non-terminal branch is never a harmless packet or a call.
    auto nested=root;
    nested.insert(nested.end(),root.begin()+2,root.end());
    reject("invalid_indexed_segment",[&]{open(nested);});
    for (W i=0;i<9;++i) write(child+i*128,link(child+(i+1)*128,16));
    reject("indexed_segment_limit",[&]{open(root);});
    write(child,link(base,16));
    reject("invalid_indexed_segment_range",[&]{open(root);});
    write(child,{0xc0033500,3});
    reject("invalid_indexed_segment",[&]{open(link(child,2));});
}
}
