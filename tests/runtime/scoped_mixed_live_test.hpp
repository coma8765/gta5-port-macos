#pragma once

inline Words generated_tiled_store(cpu::Engine& engine,services::ScopedShader& registry,
        Word output,Word header,Word code,Word args,Word config,Word image,auto&& owned,auto&& write) {
    const std::array<Word,15> store{
        0xd7460004,12|(131<<9)|(256<<18),0xf4280404,125u<<25,
        0xd7460005,13|(131<<9)|(257<<18),0x7e0c020e,0xbf8cc07f,
        0x7e000210,0x7e020211,0x7e040212,0x7e060213,0xf0200f28,4,0xbf810000};
    std::array<Word,28> meta{};
    meta[0] = 0x34333231;
    meta[1] = 0x18;
    meta[8] = 64;
    meta[16] = sizeof(meta);
    meta[17] = sizeof(store);
    meta[23] = 2;
    meta[24] = 0x20c;
    meta[26] = 0x20d;
    write(header,meta);
    write(code,store);
    write(args,std::array<Word,4>{0x3f800000,0,0,0x3f800000});
    write(config,std::array<Word,14>{0x20c,code>>8,0x20d,0,0x212,9,0x213,0xb98,0x207,8,0x208,8,0x209,1});
    check(!registry.create(engine.memory(),output+8,header,code,owned));

    const Words launch{0xc0036300,config,0,0x80000000,7,
         0xc00c7600,0x240,image>>8,0xc3800000,(127u<<14)|31,0xd1b00f2e,
         0,0,0,0,args,16<<16,1,0x4dfac,0xc0031500,16,16,1,0x41,
         0xc0004600,0x407,0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0};
    return launch;
}

// Generated fixture only. The callback checks the ordered compute output
// and stages a marker. The registered display suffix uses real Metal.
void mixed_live(cpu::Engine& engine, services::ScopedMap& mappings, const services::ScopedVm& vm,
        services::ScopedShader& registry, gpu::SubmissionCapture root, Word output,
        size_t nop, size_t wait, Word label, bool segmented) {
    constexpr Word image = 0x50000, tile = 65536, marker = 0x39000;
    constexpr Word header = 0x21000, code = 0x22000, args = 0x23000, config = 0x25000;
    const auto descriptor = output+16;
    auto write = [&](Word address, auto value) {
        engine.write(address,std::bit_cast<std::array<uint8_t,sizeof(value)>>(value));
    };
    auto load = [&](Word address) {
        std::array<uint8_t,8> bytes{};
        engine.read(address,bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    auto all = [](auto...){return true;};
    Word physical = 0x100000;
    auto map = [&](Word address, Word size) {
        write(output,uint64_t(address));
        check(!mappings.map(engine,{.rdi=output,.rsi=size,.rdx=0x32,.rcx=0x10,.r8=physical},all,all));
        physical += size;
    };
    map(image,2*tile);
    map(target,gpu::rgba_tiles(target,width,height).size);
    map(mask,tile);
    auto owned = [&](uint64_t at, size_t n, bool) { return mappings.owns_virtual(at,n); };
    const auto launch = generated_tiled_store(engine,registry,output,header,code,args,config,image,owned,write);

    ScopedVideo video;
    const Word stack = output+64, attr = output+96, entries = output+192;
    const auto port = video.dispatch(engine,mappings,services::video_out_open_nid,{.rdi=255});
    check(port == 1);
    check(!video.dispatch(engine,mappings,services::video_attribute_nid,
        {.rsp=stack,.rdi=attr,.rsi=0x8000000000000000ULL,.rcx=width,.r8=height}));
    write(entries,uint64_t(target));
    check(!video.dispatch(engine,mappings,services::video_buffers_nid,
        {.rsp=stack,.rdi=port,.rcx=entries,.r8=1,.r9=attr}));

    auto ordinary_video = video;
    auto& words = root.commands.words;
    words[wait+1] = port;
    words[words.size()-13] = port;
    for (auto j : {14,20,28,31}) words[nop+j] += 4*launch.size();
    words.insert(words.begin(),launch.begin(),launch.end());
    engine.write(root.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),4*words.size()});
    const std::array<Word,4> packet{Word(root.commands.address),0,Word(words.size()),0};
    write(descriptor,packet);
    // Exercise the handoff separately from the planner. All dispatches
    // still use captured registers, real registration and journal staging.
    for (std::string_view fault : {"missing","early","late","policy","ambiguous","superseded"}) {
        auto input = root;
        auto& stream = input.commands.words;
        stream = launch;
        MixedIndexedBindings bindings;
        auto& plan = bindings.plan;
        plan.dispatches.push_back(19);
        if (fault=="ambiguous" || fault=="superseded") {
            plan.dispatches.push_back(stream.size()+19);
            stream.insert(stream.end(),launch.begin(),launch.end());
            stream[launch.size()+7] = (image+tile)>>8;
            if (fault=="superseded") stream[launch.size()+10] = 0xd0000f2e;
        }
        stream.insert(stream.end(),{0xc0002f00,1,0xc0017a00,0x20000243,0x401});
        plan.draws.push_back(stream.size());
        stream.insert(stream.end(),{0xc0042700,3,indices+4,0,3,0});
        const auto dispatch = plan.dispatches.back();
        if (fault!="missing")
            plan.effects.push_back({SyncStep::acquire,
                fault=="early" ? dispatch-8 : fault=="late" ? stream.size() : dispatch+7,
                8,0,fault=="policy" ? 0u : 0x103c0u});
        engine.write(input.commands.address,{reinterpret_cast<const uint8_t*>(stream.data()),4*stream.size()});
        write(descriptor,std::array<Word,4>{Word(input.commands.address),0,Word(stream.size()),0});
        const auto inventory = IndexedLiveInventory::capture(engine,mappings,registry,input,descriptor,vm,false);
        auto work = capture_indexed_work(inventory,plan.dispatches,[&](auto pair) {
            return registry.verified_program(engine.memory(),pair,owned);
        });
        ScopedWriteSet journal(engine,mappings,inventory,descriptor,&vm,owned);
        MixedDenseHandoff handoff(journal,work,plan);
        for (auto at : plan.dispatches) handoff.stage(engine,mappings,inventory.diagnostic(),at);
        const indexed_detail::Bank inherited;
        const MixedIndexedRun run{inventory,bindings,inherited,plan.draws,work,journal,{},handoff};
        try {
            run.dense_producer({fault=="ambiguous" ? image+tile : image,tile},128,128,0xd1b00f2e);
            check(false);
        } catch (const gpu::Error& e) {
            check(std::string_view(e.reason)==(plan.dispatches.size()==2 ?
                "invalid_mixed_dense_producer" : "missing_indexed_pass_acquire"));
        }
        journal.discard();
        check(!load(image) && !load(image+tile));
    }
    engine.write(root.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),4*words.size()});
    write(descriptor,packet);
    constexpr Word child=0x3000000;
    Word first_word=0;
    if (segmented) {
        // Split between a user-bank update and a later draw. Keep the
        // descriptor on the parent and all scratch references in the child.
        const auto first=scoped_detail::scan_indexed(root,true).draws.at(101);
        // A terminal continuation restores compute users while an indexed
        // draw is pending. It must neither launch a grid nor change its input.
        words.insert(words.begin()+first,14,0);
        words[first]=0xc00c7600;
        words[first+1]=0x240;
        words[first+2]=73;
        nop+=14;
        const auto count=words.size()-first;
        check(count<=tile/4 && first < nop+launch.size());
        map(child,tile);
        first_word=words[first];
        for (auto j : {14,20,28,31})
            words[nop+launch.size()+j]=child+4*(nop+launch.size()+1-first);
        engine.write(child,{reinterpret_cast<const uint8_t*>(words.data()+first),4*count});
        words.resize(first);
        words.insert(words.end(),{0xc00c3f00,1,0,0,0,0,0,0,child,0,Word(count),0,0,0});
        engine.write(root.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),4*words.size()});
        write(descriptor,std::array<Word,4>{Word(root.commands.address),0,Word(words.size()),0});
    }
    ScopedQueueRegisters registers;
    QueueCompletion completion(gpu::video_slot_count);
    IndexedDispatchAudit audit;
    auto unchanged = [&] {
        check(!load(image) && !load(marker) && !load(label) && !load(mask) &&
              video.fresh_graphics() && !registers.vertex_present[0] && !audit.shared_flips);
    };
    size_t callbacks = 0;
    std::string_view mode;
    auto renderer = [&](const MixedIndexedRun& run) {
        ++callbacks;
        unchanged();
        check(run.offsets.size() == 482 && run.bindings.prefix.size() == 2 &&
              run.bindings.display.front().offset == run.bindings.plan.draws[482] &&
              run.work.next == 1 && run.inventory.memory().size() > 256 && !run.inherited.empty());
        std::vector<uint8_t> pixels(tile);
        run.journal.read_ordered_image(image,pixels);
        check(pixels[2] == 255 && pixels.back() == 255);
        auto producer = [&](Word address, size_t bytes, Word w, Word h, Word layout, std::string_view reason) {
            try { run.dense_producer({address,bytes},w,h,layout); check(false); }
            catch (const gpu::Error& e) { check(reason==e.reason); }
        };
        constexpr auto mismatch = "mismatched_mixed_dense_image";
        producer(image+tile,tile,128,128,0xd1b00f2e,mismatch);
        producer(image,tile-4,128,128,0xd1b00f2e,mismatch);
        producer(image,tile,256,64,0xd1b00f2e,mismatch);
        producer(image,tile,128,128,0xd0000f2e,mismatch);
        producer(image,tile,128,128,0xd1b00fac,mismatch);
        const auto token = run.dense_producer({image,tile},128,128,0xd1b00f2e);
        producer(image,tile,128,128,0xd1b00f2e,"invalid_mixed_dense_producer");
        run.journal.replace_tiled_image(token,gpu::rgba_tiles(image,128,128),pixels,std::vector<uint8_t>(tile,0x47));
        run.journal.stage(mode == "alias" ? predicate : marker,std::array<uint8_t,8>{7});
        check(bool(run.inventory.chain())==segmented);
        if (mode=="child_alias") run.journal.stage(child,std::array<uint8_t,4>{});
        if (mode=="child_stale") write(child,Word(0));
        if (mode == "descriptor") write(descriptor,uint64_t(root.commands.address+4));
        if (mode == "stale") write(controls,Word(0));
        return run.offsets.size() - (mode == "short");
    };
    IndexedLiveQueue bound(IndexedCompilerTools{},false,{},renderer);
    IndexedLiveQueue unbound(IndexedCompilerTools{},false,{});
    IndexedLiveQueue resumed(IndexedCompilerTools{},true,{},renderer);
    auto execute = [&](IndexedLiveQueue& queue) {
        return execute_scoped_indexed(engine,mappings,registry,video,registers,root,descriptor,
            [&] { unchanged(); return 23ull; },owned,[&] { unchanged(); return 29ull; },
            nullptr,vm,completion,&audit,queue);
    };
    auto reject = [&](std::string_view attempt, std::string_view expected) {
        mode = attempt;
        try {
            (void)execute(mode == "unbound" ? unbound : mode == "resumed" ? resumed : bound);
            check(false);
        }
        catch (const gpu::Error& e) { if (expected != e.reason) throw; }
        catch (const std::runtime_error& e) { if (expected != e.what()) throw; }
        unchanged();
        check(completion.reserve(slot).slot_ticket == 1);
    };
    reject("unbound","unsupported_indexed_offscreen_draw");
    reject("resumed","unverified_indexed_raster_queue");
    check(!callbacks);
    reject("short","incomplete_indexed_prefix");
    reject("alias","scoped_write_input_alias");
    reject("descriptor","stale_indexed_descriptor");
    write(descriptor,std::array<Word,4>{Word(root.commands.address),0,Word(words.size()),0});
    if (segmented) {
        reject("child_alias","scoped_write_command_alias");
        reject("child_stale","stale_indexed_segment");
        write(child,first_word);
    }
    reject("stale","stale_indexed_dependency");
    write(controls,0x02020202u);
    mode = "success";
    const auto result = execute(bound);
    check(result.handle == port && result.index == slot && callbacks == (segmented ? 7u : 5u) &&
          video.retired_surface_sequence(slot) == 1 && video.last_flip_ticks() == 29 &&
          completion.reserve(slot).slot_ticket == 2 && audit.shared_flips == 1 && !audit.specialized_attempts);
    check(registers.vertex_present[0] && registers.vertex[0] == matrix &&
          registers.pixel_present[0] && registers.pixel[0] == texture>>8 &&
          registers.present[0] && registers.words[0] == (segmented ? 73u : image>>8));
    check(load(image)==0x4747474747474747ull && load(marker) == 7 && load(label) == 23 && load(label+16) == 42 &&
          load(mask) == UINT64_MAX);

    // A fresh successor sees the restored display raster, never the
    // initial context or a failed attempt. Verify serial continuity too.
    auto successor = root;
    successor.sequence = 2;
    successor.commands.words = {0xc0004600,0x407};
    const auto pending = bound.pending(successor,true);
    successor.sequence = 3;
    check(pending.inherited(successor).at(0x205) == 0x240);

    // The display-only route still works without compiler tools or a
    // retained renderer. Reuse the registered display programs and inputs.
    // This stream has no prefix UC update to restore BASE_VERTEX.
    write(uc+12,0u);
    Fixture display;
    // Restore all three persistent banks after the marker. The child
    // carries the last flush event, its own scratch and the only interrupt.
    Words tail{0xc0027600,0x240,71,72,0xc0017600,0xc,73,0xc0017600,0x8c,74,0xc0004600,0x2c};
    const auto scratch=child+Word(4*(tail.size()+1));
    if (segmented) {
        tail.insert(tail.end(),{0xc0081000,0,0,0,0,0,0,0,0,0,
            0xc0055000,0x40000000,0,0,scratch,0,4,
            0xc0064900,0x514,0x20000000,scratch,0,1,0,0,
            0xc0027904,0x342,0xc8010000,scratch,
            0xc0053c00,0x13,scratch,0,1,UINT32_MAX,0x19,
            0xc0017904,0x342,0xc8000000,
            0xc0065800,0x7fc0,0xfffffffe,0xff,1,0,0x19,0x103e0,
            0xc0064900,0x528,0x42000000,label+24,0,61,0,0});
        engine.write(child,{reinterpret_cast<const uint8_t*>(tail.data()),tail.size()*4});
        display.emit({0xc0004600,0x407,0xc0004600,0x410,0xc0004600,0x2e,
                      0xc00c3f00,1,0,0,0,0,0,0,child,0,Word(tail.size()),0,0,0});
    } else display.emit({0xc0064900,0x528,0x42000000,label+24,0,61,0,0});
    auto& single = display.capture;
    single.origin = gpu::Origin::live;
    single.resources.clear();
    single.commands.address = root.commands.address;
    // A pixel uniform physically after the root can be inside the joined
    // command interval. Its bytes belong to neither physical segment.
    const Word uniform = single.commands.address + 4*single.commands.words.size()+32;
    if (segmented) {
        check(uniform+16 <= single.commands.address+4*(single.commands.words.size()-14+tail.size()));
        single.commands.words.at(display.pixel+14) = uniform;
        write(uniform,std::array<Word,4>{1,2,3,4});
    }
    single.commands.words[1] = single.commands.words[display.flip+1] = port;
    engine.write(single.commands.address,{reinterpret_cast<const uint8_t*>(single.commands.words.data()),
                                          single.commands.words.size()*4});
    write(descriptor,std::array<Word,4>{Word(single.commands.address),0,Word(single.commands.words.size()),0});
    IndexedLiveQueue ordinary(std::nullopt,false,{});
    QueueCompletion slots(gpu::video_slot_count);
    if (segmented) {
        const auto before=registers;
        auto fail=[&](std::string_view expected) {
            try {
                execute_scoped_indexed(engine,mappings,registry,ordinary_video,registers,single,descriptor,
                    [] { return 1ull; },owned,[&] {
                        if (expected=="stale_indexed_segment") write(child+8,Word(99));
                        if (expected=="stale_indexed_dependency") write(uniform+12,Word(99));
                        return 2ull;
                    },nullptr,vm,slots,&audit,ordinary);
                check(false);
            } catch (const gpu::Error& e) {
                if (std::string_view(e.reason)!=expected) throw;
            }
            check(!load(label+24) && !load(scratch) && ordinary_video.fresh_graphics() &&
                  audit.shared_flips==1 && before.words==registers.words && before.vertex==registers.vertex &&
                  before.pixel==registers.pixel);
        };
        for (Word alias : {Word(single.commands.address+4),child}) {
            single.commands.words.at(display.pixel+14) = alias;
            write(single.commands.address+4*(display.pixel+14),alias);
            fail("indexed_segment_input_alias");
        }
        single.commands.words.at(display.pixel+14) = uniform;
        write(single.commands.address+4*(display.pixel+14),uniform);
        write(child+4,Word(0x24f)); // two words cross the bank
        fail("unsupported_scoped_indexed_submission");
        write(child+4,Word(0x240));
        fail("stale_indexed_dependency");
        write(uniform+12,Word(4));
        fail("stale_indexed_segment");
        write(child+8,Word(71));
    }
    const auto done = execute_scoped_indexed(engine,mappings,registry,ordinary_video,registers,single,descriptor,
        [] { return 1ull; },owned,[] { return 2ull; },nullptr,vm,slots,&audit,ordinary);
    if (segmented) check(load(scratch)==1 && registers.words[0]==71 && registers.words[1]==72 &&
                         registers.pixel[0]==73 && registers.vertex[0]==74);
    check(done.handle == port && ordinary_video.last_flip_ticks() == 2 && load(label+24) == 61 &&
          audit.shared_flips == 2 && !audit.specialized_attempts && callbacks == (segmented ? 7u : 5u));
}
