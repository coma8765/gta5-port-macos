#pragma once

namespace {
// Enlarge the generated scalar broadcast to a complete 4 MiB image. Split
// inside a tile, with padding outside both ends and reverse install order.
void split_compute_test(gpu::SubmissionCapture input, uint64_t descriptor, uint64_t label,
                        ScopedDispatchState state) {
    constexpr size_t page = services::ScopedVm::page, size = 4u<<20, tile = 65536;
    constexpr uint64_t slot = 0x100000, base = services::ScopedVm::base, image = base+tile;
    constexpr auto cut = image+page;
    auto& words = input.commands.words;
    words[state.offset+1] = words[state.offset+2] = 128;
    words[state.offset-12] = state.user[0] = image>>8;
    words[state.offset-10] = state.user[2] = (1023u<<14)|255;
    auto engine = cpu::unicorn();
    engine->map(slot,page,6);
    engine->protect_data(slot,page,6);
    services::ScopedMap mappings;
    services::ScopedVm vm;
    services::ScopedDirect direct;
    check(!direct.allocate_range(engine->memory(),{.rsi=16u<<20,.rdx=16u<<20,.rcx=page,.r9=slot}));
    auto point = [&](uint64_t at) { engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(at)); };
    auto reserve = [&](auto& owner, uint64_t at, size_t n) {
        point(at);
        check(!owner.reserve(engine->memory(),slot,n,0x10,page));
    };
    reserve(vm,base,size+2*tile);
    auto map = [&](uint64_t at, size_t n, unsigned prot = 0x32) {
        point(at);
        auto all = [](auto,auto) { return true; };
        check(!mappings.map(*engine,{.rdi=slot,.rsi=n,.rdx=prot,.rcx=0x10,
                                     .r8=mappings.mapped_bytes()},all,all));
    };
    map(label & ~(page-1),page);
    map(input.commands.address,page);
    engine->write(input.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
    auto reject = [](std::string_view reason, auto action) {
        try { action(); }
        catch (const std::runtime_error& e) {
            if (reason != e.what()) throw;
            return;
        }
        throw std::runtime_error("accepted_invalid_compute_image");
    };
    auto clear = [&](ScopedWriteSet& journal) {
        return journal.stage_dense_compute([&] { stage_scoped_compute(input,state,journal); });
    };
    auto denied = [&](const services::ScopedVm* owner, std::string_view reason) {
        ScopedWriteSet journal(*engine,mappings,input,descriptor,owner);
        reject(reason,[&] { (void)clear(journal); });
        reject("closed_scoped_write_set",[&] { journal.commit(); });
    };
    denied(&vm,"scoped_dense_missing_owner");
    map(cut,size+tile-page,2);
    denied(&vm,"scoped_dense_owner_gap");
    map(base,tile+page);
    denied(nullptr,"scoped_dense_missing_vm");
    services::ScopedVm adjacent;
    reserve(adjacent,base,2*tile);
    reserve(adjacent,base+2*tile,size);
    denied(&adjacent,"scoped_dense_split_reservation");
    auto protect = [&](unsigned prot) {
        check(!mappings.mtypeprotect(*engine,direct,cut,size-page,0,prot));
    };
    denied(&vm,"scoped_dense_map_read_denied");
    protect(0x12);
    denied(&vm,"scoped_dense_map_write_denied");
    protect(0x32);
    engine->protect_gpu_readonly(cut,size-page);
    denied(&vm,"scoped_dense_engine_write_denied");
    protect(0x32);

    auto misaligned = state;
    misaligned.user[0] += page>>8;
    ScopedWriteSet invalid(*engine,mappings,input,descriptor,&vm);
    reject("invalid_scoped_dense_extent",[&] { stage_scoped_compute(input,misaligned,invalid); });
    std::vector<uint8_t> original(size+2*tile,0x39), data(size), result(size,0x67);
    engine->write(base,original);
    std::array<uint8_t,8> expected_label{};
    auto verify_guest = [&] {
        std::vector<uint8_t> live(original.size());
        engine->read(base,live);
        std::array<uint8_t,8> value{};
        engine->read(label,value);
        check(live==original && value==expected_label);
    };
    // A private inventory shares the ordinary commit loop. Interrupt a
    // dense output after a label store, then verify both rollback images.
    for (bool remap : {false,true}) {
        const uint64_t packet = slot+128, dcb = (label & ~(page-1))+256, list = dcb+128;
        gpu::SubmissionCapture root{gpu::Origin::live,1,1,0x7000,
            {dcb,{0xc0036400,uint32_t(list),uint32_t(list>>32),0x80000000,1}}};
        engine->write(dcb,{reinterpret_cast<const uint8_t*>(root.commands.words.data()),20});
        engine->write(packet,std::bit_cast<std::array<uint8_t,16>>(std::array<uint64_t,2>{dcb,5}));
        InterruptedCommit host(*engine,0,2);
        services::ScopedShader shaders;
        const auto inventory = IndexedLiveInventory::capture(host,mappings,shaders,root,packet,vm,false);
        ScopedWriteSet journal(host,mappings,inventory,packet,&vm,{});
        journal.stage(label,std::array<uint8_t,8>{9});
        journal.stage_dense_image(base,std::span(result).first(tile));
        if (remap) protect(0x32); // same permissions and bytes, new generation
        reject(remap ? "stale_scoped_mapping" : "scoped_write_failed",[&] { journal.commit(); });
        check(host.calls() == (remap ? 0u : 4u));
        verify_guest();
    }
    for (std::string_view mode : {"ordinary","alias","late","revoked","remapped","version",
                                  "stale","rollback","commit"}) {
        auto owner = vm;
        InterruptedCommit interrupted(*engine);
        auto& host = mode=="rollback" ? static_cast<cpu::Engine&>(interrupted) : *engine;
        ScopedWriteSet journal(host,mappings,input,descriptor,&owner);
        journal.stage(label,std::array<uint8_t,8>{9});
        if (mode=="ordinary") {
            reject("invalid_scoped_write_target",[&] { journal.stage_dense_image(image,data); });
            continue;
        }
        if (mode=="alias") {
            journal.protect_draw_input(image+size-8,8);
            reject("scoped_write_input_alias",[&] { (void)clear(journal); });
            reject("closed_scoped_write_set",[&] { journal.commit(); });
            continue;
        }
        const auto producer = clear(journal);
        check(journal.bytes()==size+8);
        journal.read_ordered_image(image,data);
        check(data[2]==255 && data[page+2]==255 && data.back()==255);
        reject("partial_scoped_image_dependency",[&] {
            journal.read_ordered_image(image,std::span(data).first(page));
        });
        if (mode=="late") {
            reject("scoped_write_input_alias",[&] { journal.stage(cut,std::array<uint8_t,8>{}); });
            continue;
        }
        if (mode=="version") {
            data.back() ^= 1;
            reject("stale_scoped_image_version",[&] { journal.replace_dense_image(producer,image,data,result); });
            continue;
        }
        journal.replace_dense_image(producer,image,data,result);
        journal.read_ordered_image(image,data);
        check(data==result && journal.bytes()==size+8);
        verify_guest();
        if (mode=="revoked") {
            check(!owner.munmap(base,size+2*tile));
            reject("stale_scoped_dense_reservation",[&] { journal.read_ordered_image(image,data); });
            reject("stale_scoped_dense_reservation",[&] { journal.commit(); });
        } else if (mode=="remapped") {
            protect(0x32); // same permissions and bytes, new mapping generation
            reject("stale_scoped_mapping",[&] { journal.read_ordered_image(image,data); });
            reject("stale_scoped_mapping",[&] { journal.commit(); });
        } else if (mode=="stale") {
            engine->write(image+size-1,std::array<uint8_t,1>{1});
            reject("stale_scoped_write_target",[&] { journal.commit(); });
            engine->write(image+size-1,std::array<uint8_t,1>{0x39});
        } else if (mode=="rollback") {
            reject("scoped_write_failed",[&] { journal.commit(); });
            check(interrupted.failed_address()==cut && interrupted.calls()==6);
        } else {
            journal.commit();
            std::ranges::copy(result,original.begin()+tile);
            expected_label[0] = 9;
        }
        verify_guest();
    }

    // Two zero clears fill the dense budget before an ordinary display
    // pass. Exercise the non-replaceable dispatch path used by this queue.
    constexpr uint64_t second = base+2*size, display = second+size, mask = display+tile;
    reserve(vm,second,size);
    map(second,size-tile);
    constexpr auto device = second+size-tile;
    map(device,tile,0x30);
    auto cpu_denied = [&] {
        auto bytes = std::span(data).first(tile);
        check(engine->memory().read(device,bytes)==cpu::CopyResult::protected_access);
        check(engine->memory().write(device,bytes)==cpu::CopyResult::protected_access);
    };
    cpu_denied();
    map(display,2*tile);
    engine->write(second,result);
    for (auto& r : input.resources)
        if (r.address == state.user[8]) std::ranges::fill(r.bytes,0);
    // The first fixture uses linear BGRA8. Use the tiled variant for
    // both zero broadcasts, including the mixed shared/device image.
    words[state.offset-9] = state.user[3] = 0xd1b00f2e;
    auto other = state;
    other.user[0] = second>>8;
    const auto start = words.begin()+state.offset;
    std::vector<uint32_t> packet(start-14,start+5);
    packet[2] = other.user[0];
    words.insert(start+5,packet.begin(),packet.end());
    other.offset += packet.size();
    engine->write(input.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
    ScopedIndexedPlan plan{.handle=1,.dispatches={state.offset,other.offset},
                           .draws={other.offset+5,other.offset+10,other.offset+15}};
    struct Display final : gpu::metal::OrderedRuns {
        Display() : OrderedRuns(Route::shared) {}
        void append(size_t n) override { check(n==3); }
        std::vector<uint8_t> finish() override { return std::vector<uint8_t>(8,0x27); }
    };
    const auto surface = gpu::rgba_tiles(display,2,1);
    const std::vector<uint8_t> zero(size);
    auto matches = [&](uint64_t at, const std::vector<uint8_t>& expected) {
        std::vector<uint8_t> live(expected.size());
        engine->read(at,live);
        check(live==expected);
    };
    for (std::string_view mode : {"budget","stale","rollback","commit"}) {
        InterruptedCommit interrupted(*engine,device,6);
        auto& host = mode=="rollback" ? static_cast<cpu::Engine&>(interrupted) : *engine;
        ScopedWriteSet journal(host,mappings,input,descriptor,&vm);
        stage_ordered_color(plan,journal,surface,[] { return 0ull; },[&](size_t at) {
            stage_scoped_compute(input,at==state.offset ? state : other,journal);
        },[&](auto before) {
            check(before.size()==tile && journal.bytes()==2*size);
            for (auto at : {image,second}) {
                journal.read_ordered_image(at,data);
                check(data==zero);
            }
            check(journal.stage_color_mask(mask,4096,display)==ScopedWriteSet::ColorLoad::clear_zero);
            return std::make_unique<Display>();
        });
        check(journal.bytes()==2*size+tile+4096);
        matches(image,result);
        matches(second,result);
        if (mode=="budget") {
            reject("invalid_scoped_dense_image",[&] { stage_scoped_compute(input,state,journal); });
            reject("closed_scoped_write_set",[&] { journal.commit(); });
        } else if (mode=="stale") {
            engine->write(second+size-1,std::array<uint8_t,1>{1});
            reject("stale_scoped_write_target",[&] { journal.commit(); });
            engine->write(second+size-1,std::array<uint8_t,1>{result.back()});
        } else if (mode=="rollback") {
            reject("scoped_write_failed",[&] { journal.commit(); });
            check(interrupted.failed_address()==display && interrupted.calls()==12);
        } else {
            journal.commit();
            matches(image,zero);
            matches(second,zero);
            matches(mask,std::vector<uint8_t>(4096,0xff));
            matches(display,std::vector<uint8_t>(8,0x27));
            break;
        }
        matches(image,result);
        matches(second,result);
        matches(display,std::vector<uint8_t>(2*tile));
    }
    cpu_denied();
    engine->unmap_data(cut,size-page);
    denied(&vm,"scoped_dense_engine_read_denied");
}
}
