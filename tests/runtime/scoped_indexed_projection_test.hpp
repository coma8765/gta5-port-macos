#pragma once

// Use the same two generated Metal draws on both sides of the PS5S limit.
// The two leading fills read 4 and 16 bytes at one constant-buffer base.
static void indexed_projection_test(const gpu::SubmissionCapture& draws, const ScopedDispatchState& clear) {
    using W=uint32_t;
    constexpr W base=0x1000000, slot=0x100000, desc=base+0xf000, table=base+0xb000;
    constexpr W lists=base+0xc000, cb=base+0xd000, label=base+0x1000, tile=65536;
    constexpr W scalar=base+6*tile, vector=base+7*tile, image=base+tile;
    auto cpu=cpu::unicorn();
    cpu->map(slot,0x4000,6);
    cpu->protect_data(slot,0x4000,6);
    auto write=[&](W at,const auto& data) {
        cpu->write(at,{reinterpret_cast<const uint8_t*>(data.data()),data.size()*sizeof(W)});
    };
    auto read=[&](W at,size_t n) {
        std::vector<uint8_t> data(n);
        cpu->read(at,data);
        return data;
    };
    services::ScopedMap mappings;
    services::ScopedVm vm;
    services::ScopedShader shaders;
    auto all=[](auto...){return true;};
    write(slot,std::array<W,2>{base,0});
    check(!mappings.map(*cpu,{.rdi=slot,.rsi=16*tile,.rdx=0x32,.rcx=0x10},all,all));
    auto owned=[&](uint64_t at,size_t n,bool){return mappings.owns_virtual(at,n);};
    for (const auto& r:draws.resources) cpu->write(r.address,r.bytes);
    // Convert the existing relocated fixture back to relative metadata so
    // it goes through the same registration as a live submission.
    for (W header:{base+0x6200,base+0x6400,base+0x6600}) {
        std::array<W,56> h{};
        std::memcpy(h.data(),read(header,sizeof(h)).data(),sizeof(h));
        for (W i:{2,8,12,32,34,38}) if (h[i]) h[i]-=header+4*i;
        h[4]=h[25]=0;
        write(header,h);
        check(!shaders.create(cpu->memory(),slot+8,header,header+256,owned));
    }
    auto program=[&](W header,const std::array<W,scoped_extra_words>& code) {
        std::array<W,28> meta{0x34333231,0x18};
        meta[8]=64; meta[16]=sizeof(meta); meta[17]=sizeof(code);
        meta[23]=2; meta[24]=0x20c; meta[26]=0x20d;
        write(header,meta);
        write(header+256,code);
        check(!shaders.create(cpu->memory(),slot+8,header,header+256,owned));
        return (header+256)>>8;
    };
    write(base+0x5204,std::array<W,1>{program(base+0x8000,clear.code)});
    const auto x=program(base+0x9000,{0xd7460000,8|(134<<9)|(256<<18),0xf4200002|(106<<6),
        0xfa000000,0xbf8cc07f,0x7e02026a,0xe0102000,0x80000100,0xbf810000});
    const auto xyzw=program(base+0xa000,{0xd7460004,8|(134<<9)|(256<<18),0xf4280002|(12<<6),
        0xfa000000,0xbf8cc07f,0x7e00020c,0x7e02020d,0x7e04020e,0x7e06020f,
        0xe01c2000,0x80000004,0xbf810000});
    write(cb,std::array<W,4>{0x71717171,2,3,4});
    size_t padding=0;
    std::vector<uint8_t> reference;
    for (bool overflow:{false,true}) {
        auto root=draws;
        root.resources.clear();
        std::vector<W> prefix;
        for (W i=0;i<padding;++i)
            prefix.insert(prefix.end(),{0xc0036400,lists+8*i,0,0x80000000,1});
        for (W i:{0,1}) {
            write(table+64*i,std::array<W,14>{0x20c,i?xyzw:x,0x20d,0,0x212,1,0x213,0x90,0x207,64,0x208,1,0x209,1});
            prefix.insert(prefix.end(),{0xc0036300,table+64*i,0,0x80000000,7,0xc0087600,0x240,
                i?vector:scalar,4<<16,i?tile/4:64,0x14204,cb,16<<16,1,0x4dfac,
                0xc0031500,i?tile/256:1,1,1,0x41});
        }
        prefix.insert(prefix.end(),{0xc0004600,0x407,0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103e0});
        auto& words=root.commands.words;
        root.commands.address-=4*prefix.size(); // Keep existing scratch packet addresses.
        words.insert(words.begin(),prefix.begin(),prefix.end());
        words.insert(words.end()-8,{0xc0064900,0x528,0x60000000,label+8,0,0,0,0});
        write(root.commands.address,words);
        const std::array<W,4> packet{W(root.commands.address),0,W(words.size()),0};
        write(desc,packet);
        const auto inputs=IndexedLiveInventory::capture(*cpu,mappings,shaders,root,desc,vm,true,0,0,owned);
        check(inputs.exceeds_projection_budget()==overflow);
        for (size_t n:{4,16}) check(inputs.operands().contains({cb,n,IndexedOperand::Source::mapping}));
        if (!overflow) padding=gpu::max_submission_resources+1-inputs.memory().size();
        const auto& frame=inputs.diagnostic();
        const auto plan=plan_scoped_indexed(inputs);
        std::vector<IndexedPassBindings> passes;
        scoped_indexed_draws(frame,0,0,0,0,0,nullptr,plan.dispatches,nullptr,&passes);
        GeneratedPairs pairs;
        pairs.write(frame,passes,{});
        IndexedCompilerTools tools{INDEXED_TEST_PYTHON,INDEXED_TEST_EXPORTER,pairs.root,
                                   "/fixture/valid","/fixture/translate"};
        for (std::string_view fault:{"descriptor","table","commit"}) {
            if (overflow && fault!="commit") continue;
            ScopedVideo video;
            ScopedQueueRegisters registers;
            QueueCompletion completion(1);
            IndexedLiveQueue queue(tools,false,{});
            auto pristine=[&] {
                check(!registers.vertex_present[0] && read(label,16)==std::vector<uint8_t>(16));
                check(read(image,3*tile)==std::vector<uint8_t>(3*tile));
                check(read(scalar,2*tile)==std::vector<uint8_t>(2*tile));
            };
            auto clock=[&] {
                pristine();
                if (fault=="descriptor") write(desc,std::array<W,1>{packet[0]+4});
                if (fault=="table") write(table+4,std::array<W,1>{xyzw});
                return 13ull;
            };
            try {
                const auto result=execute_scoped_indexed(*cpu,mappings,shaders,video,registers,root,desc,
                    clock,owned,[]{return 0ull;},nullptr,vm,completion,nullptr,queue);
                check(fault=="commit" && !result.handle && registers.vertex_present[0]);
                check(read(label,16)[0]==31 && read(label,16)[8]==13);
                check(read(scalar,256)==std::vector<uint8_t>(256,0x71));
                check(read(vector,tile)==std::vector<uint8_t>(tile,0x71));
                if (overflow) check(read(image,3*tile)==reference);
                else reference=read(image,3*tile);
                cpu->write(label,std::vector<uint8_t>(16));
                cpu->write(image,std::vector<uint8_t>(3*tile));
                cpu->write(scalar,std::vector<uint8_t>(2*tile));
            } catch (const gpu::Error& e) {
                if (fault!="table" || std::string_view(e.reason)!="stale_indexed_dependency") throw;
                pristine();
                write(table+4,std::array<W,1>{x});
            } catch (const std::runtime_error& e) {
                if (fault!="descriptor" || std::string_view(e.what())!="stale_indexed_descriptor") throw;
                pristine();
                write(desc,packet);
            }
        }
    }
}
