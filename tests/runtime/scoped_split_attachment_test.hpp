#pragma once

namespace {
// Keep the generated draw/dispatch/draw sequence. Redirect the first target
// to a full tiled image and offset its key plane by one metadata page.
void split_attachment_test(const gpu::SubmissionCapture& input, uint32_t descriptor,
        const ScopedIndexedPlan& plan, std::vector<IndexedPassBindings> passes,
        const ScopedDispatchState& state) {
    constexpr size_t tile = 65536, size = 4u << 20, page = services::ScopedVm::page;
    constexpr uint64_t slot = 0x100000, color = services::ScopedVm::base, keys = color+size+4096;
    constexpr std::array<uint32_t,8> image{
        color>>8,0xc3200000,0xffc0ff,0x91b00fac,0,0x700000,0x106b0000,keys>>16};
    auto& cx = passes.front().cx;
    cx[0x318] = color>>8;
    cx[0x325] = keys>>8;
    cx[0x3b0] = (1023u<<14)|1023;
    for (size_t i = 0; i < image.size(); ++i) passes.back().sh[16+i] = image[i];
    GeneratedPairs pack;
    pack.write(input,passes,{});
    const auto label = plan.effects.back().address;
    const auto linear = resolve_indexed_attachment(passes.back()).color;
    auto engine = cpu::unicorn();
    engine->map(slot,page,6);
    engine->protect_data(slot,page,6);
    services::ScopedMap mappings;
    services::ScopedVm vm;
    auto point = [&](uint64_t at) { engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(at)); };
    point(color);
    check(!vm.reserve(engine->memory(),slot,size+2*tile,0x10,tile));
    auto map = [&](uint64_t at, size_t n, unsigned prot = 0x32) {
        point(at);
        auto all = [](auto,auto) { return true; };
        check(!mappings.map(*engine,{.rdi=slot,.rsi=n,.rdx=prot,.rcx=0x10,
                                     .r8=mappings.mapped_bytes()},all,all));
    };
    map(linear.address-tile,2*tile); // commands, label and linear clear
    map(linear.address+tile,size);
    map(color+tile,size-tile);
    map(color,tile);
    map(color+size,page);
    map(color+size+page,page);
    map(color+size+tile,page);
    map(color+size+tile+page,page,2); // CPU only
    engine->write(input.commands.address,{reinterpret_cast<const uint8_t*>(input.commands.words.data()),
                                          input.commands.words.size()*4});
    std::vector<uint8_t> original(size,0x39), metadata(page,0x10), result(size,0x72);
    original[size-256+3] = 0xab;
    result[tile] = 0x87;
    result.back() = 0x91;
    engine->write(color,original);
    engine->write(keys,metadata);
    auto read = [&](uint64_t address, size_t n) {
        std::vector<uint8_t> data(n);
        engine->read(address,data);
        return data;
    };
    auto pristine = [&] {
        check(read(color,size)==original && read(keys,page)==metadata &&
              read(label,8)==std::vector<uint8_t>(8) && read(linear.address,tile)==std::vector<uint8_t>(tile));
    };
    for (std::string_view mode : {"denied","budget","missing","partial_color","partial_keys","partial_pair","alias",
                                  "late_alias","revoked","during","stale","rollback","commit"}) {
        auto ordered = plan;
        if (mode=="missing")
            for (auto& step : ordered.effects)
                if (step.kind==SyncStep::acquire && step.offset>state.offset)
                    step.value = 0; // no global acquire before the consumer
        cx[0x325] = (keys+(mode=="denied" ? tile : 0))>>8;
        ScopedIndexedWork work;
        work.launches.push_back({state,{}});
        // The fifth write partially changes the final key intersection
        // after a label, both color mappings and the first key intersection.
        InterruptedCommit interrupted(*engine,0,5);
        auto& host = mode=="rollback" ? static_cast<cpu::Engine&>(interrupted) : *engine;
        auto owner = vm;
        ScopedWriteSet journal(host,mappings,input,descriptor,&owner);
        journal.stage(label,std::array<uint8_t,8>{7});
        if (mode=="budget") journal.stage_dense_image(linear.address+tile,result);
        auto mutate = [&] { engine->write(keys+page-1,std::array<uint8_t,1>{1}); };
        size_t seen = 0;
        auto draw = indexed_pack_provider(pack.root,pack.pins,[&](const auto& request,const auto& pair) {
            if (!seen++) {
                check(request.initial.size()==size && request.initial.back()==0xab);
                if (mode=="during") mutate();
                if (mode=="late_alias") journal.protect_draw_input(keys+page-4,4);
                return result;
            }
            if (mode=="partial_color" || mode=="partial_keys") {
                std::vector<uint8_t> part(mode=="partial_color" ? tile : 4096);
                request.memory.read_ordered_image(mode=="partial_color" ? color : keys+page-4096,part);
                check(false);
            }
            if (mode=="partial_pair") {
                auto mixed = image;
                mixed[6] &= 0xffffff; // Same color, different fully backed keys.
                mixed[7] += 1;
                ScopedDccSamples{}.load(mixed,journal);
                check(false);
            }
            if (mode=="revoked") check(!owner.munmap(color,size+2*tile));
            const auto staged = request.bind_dcc_sample(pair.draw).tiles;
            check(std::ranges::equal(staged,result));
            return std::vector<uint8_t>(staged.begin(),staged.begin()+tile);
        });
        try {
            stage_ordered_indexed(host,mappings,input,descriptor,ordered,journal,[]{return 0ull;},work,passes,draw);
            check(seen==2);
            if (mode!="during") pristine();
            if (mode=="alias") journal.stage(keys+page-4,std::array<uint8_t,4>{});
            if (mode=="stale") mutate();
            journal.commit();
            check(mode=="commit" && read(label,8).front()==31 && read(color,size)==result &&
                  read(keys,page)==std::vector<uint8_t>(page,0xff) &&
                  read(linear.address,tile)==std::vector<uint8_t>(result.begin(),result.begin()+tile));
            return;
        } catch (const gpu::Error& e) {
            if (mode!="missing" || std::string_view(e.reason)!="missing_indexed_pass_acquire" || seen!=1) throw;
        } catch (const std::runtime_error& e) {
            const std::string_view reason(e.what());
            if (mode=="denied") check(!seen && reason=="invalid_scoped_write_target");
            else if (mode=="budget") check(!seen && reason=="invalid_scoped_dense_image");
            else if (mode.starts_with("partial")) check(seen==2 && reason=="partial_scoped_image_dependency");
            else if (mode=="alias") check(reason=="scoped_write_input_alias");
            else if (mode=="late_alias") check(seen==1 && reason=="scoped_write_input_alias");
            else if (mode=="revoked") check(seen==2 && reason=="stale_scoped_dcc_reservation");
            else if (mode=="during" || mode=="stale") {
                check(reason=="stale_scoped_write_target" && read(keys+page-1,1).front()==1);
                engine->write(keys+page-1,std::array<uint8_t,1>{0x10});
            } else if (mode=="rollback") check(reason=="scoped_write_failed" && interrupted.calls()==10 &&
                                                interrupted.failed_address()==color+size+page);
            else throw;
        }
        try { journal.commit(); check(false); }
        catch (const std::runtime_error& e) { check(std::string_view(e.what())=="closed_scoped_write_set"); }
        pristine();
    }
}
}
