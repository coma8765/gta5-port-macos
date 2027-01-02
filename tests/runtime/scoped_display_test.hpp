#pragma once

// Generated RDNA only. The optional cross-build run uses the pinned
// first_draw and translate_stage binaries through the production queue.
void display_window(bool execute, bool mixed_mask = false) {
    Fixture f;
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    services::ScopedMap mappings;
    services::ScopedVm vm;
    services::ScopedShader registry;
    constexpr Word output=0x40000, commands=0x28000, label=0x38000, descriptor=output+16;
    engine.map(output,services::ScopedVm::page,6);
    auto all = [](auto...){ return true; };
    auto write = [&](Word address, auto data) {
        engine.write(address,std::bit_cast<std::array<uint8_t,sizeof(data)>>(data));
    };
    auto map = [&](Word at,Word n,Word physical) {
        write(output,uint64_t(at));
        check(!mappings.map(engine,{.rdi=output,.rsi=n,.rdx=0x32,.rcx=0x10,.r8=physical},all,all));
    };
    map(0x8000,output-0x8000,0);
    map(target,gpu::rgba_tiles(target,width,height).size,0x200000);
    map(mask,65536,0x600000);
    auto& root=f.capture;
    root.origin=gpu::Origin::live;
    root.commands.address=commands;
    for (const auto& r : root.resources) engine.write(r.address,r.bytes);
    root.resources.clear();

    // Fetch XY at semantic 0, export (x,y,0,1) and packed red MRT0.
    const Words vs{0xf4080404,0xfa000000,0xbf8cc07f,0xbe9404c1,0xd5010000,0x00520b08,
                   0xe0042000,0x80040900,0xbf8c3f70,
                   0x7e040280,0x7e0602f2,0xf80008cf,0x03020a09,0xbf810000};
    const Words ps{0x7e040280,0x7e0602f2,0x5e080503,0x5e0a0702,0xf8001c0f,0x0504,0xbf810000};
    for (bool vertex : {true,false}) {
        const Word header=vertex ? vs_header : ps_header, code=vertex ? vs_code : ps_code;
        const auto& body=vertex ? vs : ps;
        std::array<Word,54> h{};
        h[0]=0x34333231; h[1]=0x18; h[2]=128-8; h[8]=96-32;
        h[16]=sizeof(h); h[17]=body.size()*4;
        h[22]=(vertex ? 2u : 1u)<<16; h[23]=4;
        h[24]=vertex ? 0xc8 : 8; h[26]=h[24]+1;
        h[28]=vertex ? 0x8a : 0xa; h[29]=vertex ? 0x80012000 : 0x20034000;
        h[30]=h[28]+1; h[31]=vertex ? 8 : 4;
        h[32]=184-128; h[43]=11;
        std::fill_n(h.begin()+46,6,UINT32_MAX);
        if (vertex) {
            h[50]=0xffff0000; h[51]=2; h[12]=208-48; h[20]=1; h[52]=0x00020900;
        }
        write(header,h);
        engine.write(code,{reinterpret_cast<const uint8_t*>(body.data()),body.size()*4});
        check(!registry.create(engine.memory(),output,header,code,all));
    }
    write(sh,std::array<Word,16>{0xc8,vs_code>>8,0xc9,0,8,ps_code>>8,9,0,
        0x8a,0x80012000,0x8b,8,0xa,0x20034000,0xb,4});
    write(table,std::array<Word,4>{vertices,8<<16,3,0x4022c});
    write(metadata,0u);
    write(vertices,std::array<float,6>{-1,-1,3,-1,-1,3});
    write(indices,std::array<uint16_t,3>{0,1,2});
    auto& w=root.commands.words;
    w.resize(9);
    write(cx+8*w[8],std::array<Word,4>{0x2d5,0x02002000,0x207,0});
    w[8]+=2;
    f.emit({0xc0036300,sh,0,0x80000000,8,0xc0036400,uc,0,0x80000000,2,
            0xc0047600,0x8c,table,0,metadata,0,0xc0027600,12,33,44,
            0xc0002f00,1,0xc0017a00,0x20000243,0x400});
    for (unsigned i=0;i<2;++i) f.emit({0xc0042700,3,indices,0,3,0});
    const auto flip=w.size();
    f.emit({0xc004105c,1,slot,1,0,0,0xc0064900,0x528,0x42000000,label,0,42,0,0});
    w[1]=1;
    write(descriptor,std::array<Word,4>{commands,0,Word(w.size()),0});
    engine.write(commands,{reinterpret_cast<const uint8_t*>(w.data()),w.size()*4});
    auto owned=[&](uint64_t a,size_t n,bool){ return mappings.owns_virtual(a,n); };
    auto project=[&] {
        const auto inventory=IndexedLiveInventory::capture(engine,mappings,registry,root,descriptor,vm,false,0,0,owned);
        IndexedCompilerWindows windows(inventory,target,width,height,true);
        return windows.project(0,1,engine.memory(),registry,owned);
    };
    {
        const auto inventory=IndexedLiveInventory::capture(engine,mappings,registry,root,descriptor,vm,false,0,0,owned);
        auto bindings=scoped_mixed_indexed_draws(inventory,target,width,height,true);
        check(indexed_detail::translated_display(bindings,true));
        auto& suffix=bindings.suffix;
        auto reject=[&](size_t ordinal,std::string_view reason) {
            try { (void)indexed_detail::translated_display(bindings,true); check(false); }
            catch (const gpu::Error& e) {
                check(e.reason==reason && e.offset==bindings.plan.draws.at(ordinal) && e.draw_index==ordinal);
            }
        };
        // Model a retained draw before the wait. The suffix must use
        // absolute ordinals even across a batch boundary.
        bindings.plan.draws.insert(bindings.plan.draws.begin(),0);
        bindings.plan.pre_wait_count=1;
        reject(1,"invalid_indexed_batch_order");
        suffix.front().first_ordinal=1;
        auto& passes=suffix.front().passes;
        std::swap(passes[0],passes[1]);
        reject(1,"invalid_indexed_batch_order");
        std::swap(passes[0],passes[1]);
        auto last=std::move(passes.back());
        passes.pop_back();
        reject(2,"missing_indexed_pair");
        suffix.push_back({2,{std::move(last)}});
        check(indexed_detail::translated_display(bindings,true));
        suffix.clear();
        reject(1,"missing_indexed_pair");
    }
    auto window=project();
    const auto wire=indexed_context_wire(1,window.pass,{});
    check(decode_indexed_context(window.capture,1,wire).draw==flip-6);
    window.capture.commands.words[flip+1]++;
    try { (void)decode_indexed_context(window.capture,1,wire); check(false); }
    catch (const std::runtime_error& e) { check(e.what()==std::string_view("invalid_indexed_context")); }
    write(table+8,2u);
    try { (void)project(); check(false); }
    catch (const gpu::Error& e) { check(e.reason==std::string_view("incomplete_indexed_compiler_fetch")); }
    write(table+8,3u);
    if (!execute) {
        // Exercise the translated load rule without the external compiler. A two-pixel
        // surface leaves padding at the end of the journal's 64 KiB capture.
        const auto surface=gpu::rgba_tiles(target,2,1);
        auto load=[&] {
            ScopedWriteSet journal(engine,mappings,root,descriptor,&vm);
            const auto original=journal.capture_chain_surface(target,surface.size);
            return indexed_detail::with_translated_display_load(journal,surface,original,mask,4096,
                [](auto initial) { return initial.has_value(); });
        };
        write(mask,0xf0ff00a7u);
        check(!load());
        write(target+surface.size-1,uint8_t{1});
        try { (void)load(); check(false); }
        catch (const std::runtime_error& e) {
            check(e.what()==std::string_view("unverified_indexed_color_load"));
        }
        // Resolved masks still select clear or preserve even with nonzero backing.
        write(mask,0u);
        check(!load());
        engine.write(mask,std::vector<uint8_t>(4096,0xff));
        check(load());
        return;
    }
    ScopedVideo video;
    const Word stack=output+64, attr=output+96, entries=output+192;
    check(video.dispatch(engine,mappings,services::video_out_open_nid,{.rdi=255})==1);
    check(!video.dispatch(engine,mappings,services::video_attribute_nid,
        {.rsp=stack,.rdi=attr,.rsi=0x8000000000000000ULL,.rcx=width,.r8=height}));
    write(entries,uint64_t(target));
    check(!video.dispatch(engine,mappings,services::video_buffers_nid,
        {.rsp=stack,.rdi=1,.rcx=entries,.r8=1,.r9=attr}));
    ScopedQueueRegisters registers;
    QueueCompletion completion(gpu::video_slot_count);
    IndexedDispatchAudit audit;
    IndexedLiveQueue queue(indexed_live_tools(),false,{});
    check(queue.has_compiler());
    auto submit=[&] {
        execute_scoped_indexed(engine,mappings,registry,video,registers,root,descriptor,
            []{return 23ull;},owned,[]{return 29ull;},nullptr,vm,completion,&audit,queue);
    };
    if (mixed_mask) {
        write(mask,0xf0ff00a7u);
        // Even a single nonzero alpha byte prevents the zero-load proof.
        write(target+3,uint8_t{1});
        try { submit(); check(false); }
        catch (const std::runtime_error& e) {
            check(e.what()==std::string_view("unverified_indexed_color_load"));
        }
        std::array<uint8_t,4> data{};
        engine.read(target,data);
        check((data==std::array<uint8_t,4>{0,0,0,1}));
        engine.read(mask,data);
        check(std::bit_cast<Word>(data)==0xf0ff00a7u);
        engine.read(label,data);
        check(std::bit_cast<Word>(data)==0u);
        check(!audit.translated_display_draws && !audit.shared_flips && !video.retired_surface_sequence(slot));
        write(target+3,uint8_t{0});
    }
    submit();
    std::array<uint8_t,4> pixel{};
    engine.read(target,pixel);
    check((pixel==std::array<uint8_t,4>{0,0,255,255}));
    std::array<uint8_t,4> data{};
    engine.read(mask,data);
    check(std::bit_cast<Word>(data)==UINT32_MAX);
    engine.read(label,data);
    check(std::bit_cast<Word>(data)==42u);
    check(audit.translated_display_draws==2 && audit.shared_flips==1 &&
          video.retired_surface_sequence(slot)==1 && completion.reserve(slot).slot_ticket==2);
}
