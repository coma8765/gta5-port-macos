#pragma once

// Synthetic packet order only. The two metadata allocations deliberately
// differ, and a user value naming display keys is not evidence of a store.
static void indexed_flip_test() {
    constexpr uint32_t base = 0x1000000, color = base+0x20000, draw_keys = base+0x40000;
    constexpr uint32_t display_keys = base+0x50000, code = base+0x6100, cb = base+0x7000;
    constexpr uint32_t label = base+0x3000, cx = base+0x4000, sh = base+0x5000;
    gpu::SubmissionCapture input{};
    input.origin = gpu::Origin::live;
    input.queue_id = input.sequence = 1;
    input.submit_pc = 0x4000000;
    input.commands.address = base;
    auto table = [&](uint32_t address, std::vector<uint32_t> data) {
        auto& r = input.resources.emplace_back();
        r.address = address;
        r.bytes.resize(data.size()*4);
        std::memcpy(r.bytes.data(),data.data(),r.bytes.size());
    };
    table(cx,{0x318,color>>8,0x390,0,0x325,draw_keys>>8,0x3a8,0,
        0x31b,0,0x31c,0x10008024,0x31d,0,0x31e,0x180028,0x31f,0,0x398,0,
        0x321,0,0x3a0,0,0x3b0,(127u<<14)|127,0x3b8,0x4dc6c000});
    table(sh+256,{0x20c,code>>8,0x20d,0,0x207,64,0x208,1,0x209,1,0x212,1,0x213,0x90});
    table(sh+512,{0xc8,(base+0xa100)>>8,0xc9,0,8,(base+0xb100)>>8,9,0});
    table(sh,{0x20c,code>>8,0x20d,0,0x207,8,0x208,8,0x209,1,0x212,1,0x213,0x992});
    auto& w = input.commands.words;
    for (unsigned i = 0; i < 8; ++i)
        w.insert(w.end(),{0xc0036300,sh+256,0,0x80000000,7,
            0xc0087600,0x240,base+0x8000+i*256,4<<16,64,0x14204,cb,16<<16,1,0x4dfac,0xc0031500,1,1,1,0x41,
            0xc000102c,0,0xc0004600,0x410,0xc0065800,0x7fc0,0xfffffffe,0xff,1,0,0x19,0x380,
            0xc0017904,0x342,0xc2000000});
    w.insert(w.end(),{0xc0036300,sh+512,0,0x80000000,4,
        0xc0039f00,cx,0,0x80000000,14,0xc0002f00,1,0xc0012600,base+0x9000,0,
        0xc0001300,3,0xc0017a00,0x20000243,0x400});
    const auto first_draw = w.size()+3;
    for (unsigned i = 0; i < 5; ++i)
        w.insert(w.end(),{0xc0017600,0xc,i,0xc0033500,3,0,3,0});
    w.insert(w.end(),{0xc000102c,0,0xc0004600,0x407});
    ordered_fixture::barrier(input.commands);
    w.insert(w.end(),{0xc0017904,0x342,0xc2000000});
    const auto grid = w.size()+16;
    w.insert(w.end(),{0xc0036300,sh,0,0x80000000,7,
        0xc0097600,0x240,display_keys,0,0,0,0,0,0,0,0,0xc0031500,4,5,1,0x41,
        0xc0004600,0x407,0xc0004600,0x410,0xc0065800,0x02007fc0,0xfffffffe,0xff,1,0,0x19,0x8000,
        0xc0064900,0x528,0x60010000,label,0,0,0,0});
    const auto flip = w.size();
    w.insert(w.end(),{0xc004105c,1,3,1,7,9,
        0xc0064900,0x528,0x40000000,label+8,0,1,0,0,
        0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0,
        0xc0064900,0x528,0x40000000,label+16,0,2,0,0,
        0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0,
        0xc0064900,0x528,0x42000000,label+24,0,3,0,0});
    auto reject = [&](const auto& frame, bool candidate) {
        for (bool preliminary : {true,false}) {
            bool seen = false;
            try {
                scoped_detail::scan_indexed(frame,preliminary,nullptr,nullptr,[&](const auto& probe) {
                    check(candidate && probe.handle == 1 && probe.slot == 3 && probe.flip == flip);
                    check(probe.draws.size() == 5 && probe.draws.front() == first_draw &&
                          probe.dispatches.size() == 9 && probe.dispatches.back() == grid);
                    check(probe.suffix.size() == 6 && probe.suffix.front().timestamp && probe.suffix.back().interrupt);
                    for (size_t i = 0; i < 5; ++i)
                        check(probe.suffix[i+1].offset == flip+6+8*i &&
                              probe.suffix[i+1].kind == (i%2 ? SyncStep::acquire : SyncStep::release));
                    seen = true;
                });
                check(false);
            } catch (const gpu::Error& e) {
                check(seen == candidate);
                if (candidate) check(e.offset == grid && e.operation == 0xc0031500 &&
                    std::string_view(e.reason) == "unverified_indexed_display_dispatch");
            }
        }
    };
    check(scoped_queue_work(input,true) == ScopedQueueWork::indexed);
    reject(input,true);
    for (auto pos : {grid+1,grid+6,grid+16,flip-5,flip+1,flip+3,flip+9,flip+20,flip+24,flip+37,flip+38}) {
        auto bad = input;
        bad.commands.words[pos] = 0;
        reject(bad,false);
    }
    for (size_t end = flip+6; end < w.size(); ++end) {
        auto bad = input;
        bad.commands.words.resize(end);
        reject(bad,false);
    }
    auto swapped = input;
    auto start = swapped.commands.words.begin()+flip+6;
    std::swap_ranges(start,start+8,start+8);
    reject(swapped,false);

    auto engine = cpu::unicorn();
    constexpr uint32_t slot = 0x100000, desc = slot+256, extent = 0x60000;
    engine->map(slot,0x4000,6);
    engine->protect_data(slot,0x4000,6);
    auto store = [&](uint64_t address, auto value) {
        engine->write(address,std::bit_cast<std::array<uint8_t,sizeof(value)>>(value));
    };
    services::ScopedMap mappings;
    services::ScopedVm vm;
    services::ScopedShader shaders;
    auto all = [](auto...){ return true; };
    store(slot,uint64_t(base));
    check(!mappings.map(*engine,{.rdi=slot,.rsi=extent,.rdx=0x32,.rcx=0x10},all,all));
    ScopedVideo video;
    check(video.dispatch(*engine,mappings,services::video_out_open_nid,{.rdi=255}) == 1);
    store(slot+24,std::array<uint64_t,2>{1,0});
    store(slot+48,std::array<uint32_t,20>{0,0,0,128,128,0,0,0,0,0x80000000,0,0,0x208});
    store(slot+128,std::array<uint64_t,12>{color-65536,display_keys+4096,0,0,
        color,display_keys,0,0,color+65536,display_keys+8192});
    check(!video.dispatch(*engine,mappings,services::video_buffers_nid,
        {.rsp=slot+16,.rdi=1,.rdx=2,.rcx=slot+128,.r8=3,.r9=slot+48}));
    video.validate_first_compressed_slot(*engine,mappings,1,3);
    auto invalid_slot = [&](const ScopedVideo& state, const services::ScopedMap& map,
                            uint32_t handle, uint32_t index, std::string_view reason) {
        try { state.validate_first_compressed_slot(*engine,map,handle,index); }
        catch (const std::runtime_error& e) { check(e.what() == reason); return; }
        check(false);
    };
    invalid_slot(video,mappings,2,3,"invalid_scoped_surface_flip");
    invalid_slot(video,mappings,1,1,"invalid_scoped_surface_flip");
    invalid_slot(video,{},1,3,"unowned_scoped_surface");
    const auto& group = *video.registration(1);
    for (const auto& r : input.resources) engine->write(r.address,r.bytes);
    input.resources.clear();
    store(desc,std::array<uint32_t,4>{base,0,uint32_t(w.size()),0});
    engine->write(base,{reinterpret_cast<const uint8_t*>(w.data()),w.size()*4});
    ScopedQueueRegisters registers;
    QueueCompletion completion(gpu::video_slot_count);
    IndexedLiveQueue queue({},false,{});
    auto owned = [&](uint64_t a,size_t n,bool) { return mappings.owns_virtual(a,n); };
    auto snapshot = [&] {
        std::vector<uint8_t> bytes(extent);
        engine->read(base,bytes);
        return bytes;
    };
    auto fail = [&](size_t offset, std::string_view reason) {
        const auto before = snapshot();
        auto clock = [] { check(false); return 0ull; };
        try {
            execute_scoped_indexed(*engine,mappings,shaders,video,registers,input,desc,
                clock,owned,clock,nullptr,vm,completion,nullptr,queue);
            check(false);
        } catch (const gpu::Error& e) {
            if (e.offset != offset || e.reason != reason) throw;
        }
        check(snapshot() == before && video.fresh_graphics() && !video.retired_flips() &&
              !completion.busy() && !registers.vertex_present[0]);
    };
    for (auto address : {color,display_keys,base,desc}) {
        w[flip+9] = address;
        store(base+4*(flip+9),address);
        fail(flip+6,"invalid_indexed_display_release");
    }
    w[flip+9] = label+8;
    store(base+4*(flip+9),label+8);
    fail(15,"unverified_indexed_display_program");
    std::array<uint32_t,28> header{0x34333231,0x18};
    header[8]=64; header[16]=sizeof(header); header[17]=4*scoped_extra_words;
    header[23]=2; header[24]=0x20c; header[26]=0x20d;
    store(code-256,header);
    store(code,std::array<uint32_t,scoped_extra_words>{0xd7460000,8|(134<<9)|(256<<18),
        0xf4200002|(106<<6),0xfa000000,0xbf8cc07f,0x7e02026a,0xe0102000,0x80000100,0xbf810000});
    check(!shaders.create(engine->memory(),slot+8,code-256,code,owned));
    fail(first_draw,"unverified_indexed_display_program");
    store(cx+4,uint32_t(group.addresses.front()>>8));
    fail(first_draw,"mismatched_indexed_display_attachment");
    store(cx+4,color>>8);
    store(cx+20,display_keys>>8);
    fail(first_draw,"aliased_indexed_draw_metadata");
    store(cx+20,draw_keys>>8);
    for (uint32_t type : {1,2}) {
        const auto at = type == 2 ? base+0xa000 : base+0xb000;
        header[22] = type<<16;
        header[24] = type == 2 ? 0xc8 : 8;
        header[26] = header[24]+1;
        store(at,header);
        check(!shaders.create(engine->memory(),slot+8,at,at+256,owned));
    }
    // All three pairs are registered. The final bank still cannot use the
    // eight-user fill ABI or infer a write from its first word.
    fail(grid,"unsupported_indexed_compute_layout");
    store(sh+52,0x90u);
    fail(grid,"invalid_indexed_display_bank");
    store(sh+52,0x992u);
    store(sh+20,0u);
    fail(grid,"invalid_indexed_display_grid");
    store(sh+20,8u);
    {
        const auto ticket = completion.reserve(3);
        try {
            execute_scoped_indexed(*engine,mappings,shaders,video,registers,input,desc,
                []{return 0ull;},owned,[]{return 0ull;},nullptr,vm,completion,nullptr,queue);
            check(false);
        } catch (const gpu::Error& e) {
            check(std::string_view(e.reason) == "queue_completion_pending" && e.offset == flip);
        }
        check(completion.flip_pending() && !video.retired_flips());
    }
    // A private expanded draw covers the color and draw keys. Even that
    // entire key plane cannot satisfy the separate scanout overwrite.
    const auto before = snapshot();
    ScopedWriteSet journal(*engine,mappings,input,desc);
    const auto layout = gpu::rgb10a2_dcc_layout(color,draw_keys,128,128);
    journal.stage_dcc_attachment(layout,[](auto initial) {
        return std::vector<uint8_t>(initial.size(),0x55);
    });
    auto plane = [&](gpu::BufferRange range, uint8_t value) {
        std::vector<uint8_t> bytes(range.bytes);
        journal.read_ordered_image(range.address,bytes);
        check(std::ranges::all_of(bytes,[&](auto b){ return b == value; }));
    };
    plane(layout.color,0x55);
    plane(layout.keys,0xff);
    plane({display_keys,group.metadata_size()},0);
    using Write = services::VideoBuffers::MetadataWrite;
    for (Write span : {Write{draw_keys,4096},Write{display_keys,4095}}) {
        try { group.validate_metadata_overwrite(3,color,std::array{span}); }
        catch (const std::runtime_error&) { continue; }
        check(false);
    }
    group.validate_metadata_overwrite(3,color,std::array{Write{display_keys,4096}});
    journal.discard();
    check(before == snapshot() && !video.retired_flips());
    video.retire_validated_flip(2,0,1);
    invalid_slot(video,mappings,1,3,"invalid_scoped_surface_flip");
}
