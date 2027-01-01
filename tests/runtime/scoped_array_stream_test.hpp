#pragma once

namespace {
void array_stream_test(cpu::Engine& engine, services::ScopedMap& mappings, services::ScopedShader& registry,
                       gpu::SubmissionCapture frame, uint32_t base, uint32_t image) {
    using W=uint32_t;
    auto& w=frame.commands.words;
    w[36]=(128u<<14)|32; // 129x129, two layers of four tiles each
    // A predicated child changes UC but both register histories reach the
    // same two draws. Each physical draw needs just one array binding.
    for (bool conflict : {false,true}) {
        auto sample=frame;
        auto& words=sample.commands.words;
        const W child=base+6144;
        const auto change=conflict ? std::array<W,3>{0xc0017600,0x10,0}
                                   : std::array<W,3>{0xc0017900,0x24a,2};
        engine.write(child,std::bit_cast<std::array<uint8_t,12>>(change));
        words.insert(words.end()-5,{0xc0023f01,child,0,3});
        words.insert(words.end(),w.end()-5,w.end());
        engine.write(sample.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
        services::ScopedVm reservation;
        ScopedResourceState queue;
        auto observe=[&]{
            return resource_detail::Snapshotter(engine,mappings,sample,registry,queue,nullptr)
                .independent_dependencies(reservation);
        };
        if (conflict) {
            // Changing the layer count on one path must not select a winner.
            journal_reject("invalid_indexed_array_binding",observe);
            check(queue.paths.size()==1 && queue.paths.front().sh.empty());
            continue;
        }
        const auto info=observe();
        check(queue.paths.size()==2 && queue.paths[0].uc.at(0x24a)!=queue.paths[1].uc.at(0x24a));
        check(info.missing.empty() && info.overflow.empty());
        ScopedWriteSet journal(engine,mappings,sample,base+5104,&reservation);
        for (const auto& request : info.arrays) journal.pin_array(request,{});
        check(info.arrays.size()==2 && info.arrays[0].draw==words.size()-10 &&
              info.arrays[1].draw==words.size()-5 && info.arrays[0].descriptor==info.arrays[1].descriptor);
        journal_reject("invalid_indexed_array_binding",[&]{journal.pin_array(info.arrays.front(),{});});
        journal_reject("closed_scoped_write_set",[&]{journal.commit();});
    }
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
}
}
