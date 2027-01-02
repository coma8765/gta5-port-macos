#pragma once

namespace {
void array_stream_test(cpu::Engine& engine, services::ScopedMap& mappings, services::ScopedShader& registry,
                       gpu::SubmissionCapture frame, uint32_t base, uint32_t image, uint32_t slot) {
    using W=uint32_t;
    auto& w=frame.commands.words;
    w[36]=(128u<<14)|32; // 129x129, two layers of four tiles each
    engine.write(frame.commands.address,{reinterpret_cast<const uint8_t*>(w.data()),w.size()*4});
    services::ScopedVm vm;
    ScopedResourceState state;
    auto extra=resource_detail::Snapshotter(engine,mappings,frame,registry,state,nullptr)
        .independent_dependencies(vm);
    check(extra.missing.empty() && extra.overflow.empty() && extra.arrays.size()==1);
    check(std::ranges::find(frame.resources,image,&gpu::Resource::address)==frame.resources.end());
    const auto use=extra.arrays.front();
    check(use.slot==0 && use.draw==w.size()-5 && std::ranges::equal(use.descriptor,std::span(w).subspan(34,8)));
    const W label=base+5120;
    const std::array<uint8_t,4> zero{}, value{2,4,6,8};
    engine.write(label,zero);
    for (W i=0;i<8;++i) engine.write(image+i*65536,std::array<uint8_t,4>{uint8_t(i+1),2,3,4});
    auto bind=[&]{return ScopedWriteSet(engine,mappings,frame,base+5104,&vm);};
    auto unchanged=[&]{
        std::array<uint8_t,4> bytes;
        engine.read(label,bytes);
        check(bytes==zero);
    };
    auto check_tile=[&](W layer,W x,W y,W width,W height,std::span<const uint8_t> pixels) {
        check(layer<2 && !(x%128) && !(y%128) && width==(x ? 1u : 128u) && height==(y ? 1u : 128u));
        check(pixels.size()==4*width*height && pixels[0]==1+4*layer+x/128+y/64 &&
              pixels[1]==2 && pixels[2]==3 && pixels[3]==4);
    };
    for (int i=0;i<3;++i) {
        auto journal=bind();
        journal.pin_array(use,{});
        journal.stage(label,value);
        auto bad=use;
        if (!i) ++bad.draw;
        if (i==1) bad.slot=4;
        if (i==2) bad.descriptor[4]=0;
        journal_reject("unverified_indexed_array",[&]{journal.stream_array(bad,check_tile);});
        journal_reject("closed_scoped_write_set",[&]{journal.commit();});
        unchanged();
    }
    {
        auto journal=bind();
        journal.pin_array(use,{});
        journal.stage(label,value);
        journal_reject("unbound_indexed_array",[&]{journal.commit();});
        unchanged();
    }
    {
        auto journal=bind();
        journal.pin_array(use,{});
        journal_reject("scoped_write_input_alias",[&]{journal.stage(image+8*65536-4,value);});
    }
    {
        auto journal=bind();
        std::stop_source cancel;
        journal.pin_array(use,cancel.get_token());
        journal.stage(label,value);
        size_t visits=0;
        journal_reject("cancelled",[&]{
            journal.stream_array(use,[&](auto...){++visits; cancel.request_stop();});
        });
        check(visits==1);
        unchanged();
    }
    for (bool after : {false,true}) {
        auto journal=bind();
        journal.pin_array(use,{});
        journal.stage(label,value);
        if (after) journal.stream_array(use,check_tile);
        engine.write(image+8*65536-4,value); // even untouched edge padding is pinned
        journal_reject("stale_indexed_array",[&]{
            if (after) journal.commit();
            else journal.stream_array(use,check_tile);
        });
        unchanged();
        engine.write(image+8*65536-4,zero);
    }
    {
        auto journal=bind();
        journal.pin_array(use,{});
        auto next=use;
        next.draw+=5;
        journal.pin_array(next,{});
        journal.stage(label,value);
        size_t count=0;
        for (auto request : {use,next})
            journal.stream_array(request,[&](auto... args){check_tile(args...); ++count;});
        check(count==16);
        unchanged();
        journal.commit();
        std::array<uint8_t,4> bytes;
        engine.read(label,bytes);
        check(bytes==value);
    }
    // The array is borrowed for the independent pass. Neither its
    // snapshot nor any single tile grants access to the other layers.
    {
        constexpr uint64_t first=services::ScopedVm::base+(64u<<20);
        constexpr size_t tile=65536, page=services::ScopedVm::page;
        auto reserve=[&](auto& owner,uint64_t at,size_t n) {
            engine.write(slot,std::bit_cast<std::array<uint8_t,8>>(at));
            check(!owner.reserve(engine.memory(),slot,n,0x10,page));
        };
        reserve(vm,first,6*tile);
        auto map=[&](uint64_t at,size_t n,W protection=0x32) {
            engine.write(slot,std::bit_cast<std::array<uint8_t,8>>(at));
            check(!mappings.map(engine,{.rdi=slot,.rsi=n,.rdx=protection,.rcx=0x10,
                .r8=(128u<<20)+at-first},[&](auto a,auto bytes){return vm.contains(a,bytes);},
                [](auto,auto){return true;}));
        };
        auto capture=[&](uint64_t at,const services::ScopedVm& owner) {
            auto sample=frame;
            sample.resources.clear();
            auto& words=sample.commands.words;
            words[34]=W(at>>8);
            words[35]=(50u<<20)|(3u<<30);
            words[36]=0; // two 4x1 RGB10A2 layers, independent padding
            engine.write(sample.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
            ScopedResourceState initial;
            auto info=resource_detail::Snapshotter(engine,mappings,sample,registry,initial,nullptr)
                .independent_dependencies(owner);
            check(info.missing.empty() && info.arrays.size()==1);
            check(std::ranges::find(sample.resources,at,&gpu::Resource::address)==sample.resources.end());
            return std::pair{std::move(sample),info.arrays.front()};
        };
        map(first+tile,tile);
        journal_reject("unreadable_indexed_array",[&]{capture(first,vm);}); // gap
        map(first,tile);
        services::ScopedVm separate;
        reserve(separate,first,tile);
        reserve(separate,first+tile,tile);
        journal_reject("unreadable_indexed_array",[&]{capture(first,separate);});
        map(first+2*tile,tile,2);
        journal_reject("unreadable_indexed_array",[&]{capture(first+tile,vm);});
        map(first+3*tile,page);
        map(first+3*tile+page,2*tile-page);
        journal_reject("unreadable_indexed_array",[&]{capture(first+3*tile,vm);});
        auto [sample,request]=capture(first,vm);
        engine.write(first,zero);
        engine.write(first+tile,value);
        engine.write(label,zero);
        auto stream=[&](auto& journal) {
            unsigned visits=0;
            journal.stream_array(request,[&](W layer,W x,W y,W width,W height,std::span<const uint8_t> blocks) {
                check(layer==visits++ && !x && !y && width==4 && height==1 && blocks.size()==16);
                check(std::ranges::equal(blocks.first(4),layer ? value : zero));
            });
            check(visits==2);
        };
        {
            ScopedWriteSet journal(engine,mappings,sample,base+5104,&separate);
            journal_reject("invalid_scoped_image_input",[&]{journal.pin_array(request,{});});
        }
        {
            ScopedWriteSet journal(engine,mappings,sample,base+5104,&vm);
            journal.pin_array(request,{});
            journal_reject("scoped_write_input_alias",[&]{journal.stage(first+2*tile-4,value);});
        }
        for (unsigned trial=0;trial<4;++trial) {
            auto owner=vm;
            ScopedWriteSet journal(engine,mappings,sample,base+5104,&owner);
            journal.pin_array(request,{});
            journal.stage(label,value);
            stream(journal);
            if (trial==0) {
                engine.write(first+2*tile-4,value);
                journal_reject("stale_indexed_array",[&]{journal.commit();});
                engine.write(first+2*tile-4,zero);
            } else if (trial==1) {
                check(!owner.munmap(first,6*tile));
                journal_reject("stale_scoped_copy_reservation",[&]{journal.commit();});
            } else if (trial==2) {
                map(first+5*tile,tile);
                journal_reject("stale_scoped_mapping",[&]{journal.commit();});
            } else {
                journal.commit();
                std::array<uint8_t,4> bytes;
                engine.read(label,bytes);
                check(bytes==value);
                break;
            }
            unchanged();
        }
    }
}
}
