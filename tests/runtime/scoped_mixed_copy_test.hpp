#pragma once

#include "scoped_copy_program_test.hpp"
#include "scoped_copy_plan.hpp"
#include "scoped_indexed_work.hpp"
#include "scoped_queue.hpp"
#include "ordered_color.hpp"

namespace {
void mixed_copy_test() {
    using Word = uint32_t;
    // Keep data and program storage distinct from the immutable command
    // stream. Use real registration, map ownership and journal publication.
    constexpr Word base = 0x1000000, slot = 0x100000, dcb = base, desc = base+0x1000;
    constexpr Word header = base+0x2000, code = base+0x3000, table = base+0x4000;
    constexpr Word constants = base+0x5000, indices = base+0x6000, label = base+0x7000;
    constexpr Word source = base+0x10000, target = base+0x30000, display = base+0x80000;
    constexpr Word in_keys = base+0x90000, out_keys = base+0xa0000;
    constexpr size_t tile = 65536;
    auto engine = cpu::unicorn();
    engine->map(slot,0x4000,6);
    engine->protect_data(slot,0x4000,6);
    engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(uint64_t(base)));
    services::ScopedMap mappings;
    auto all = [](uint64_t,uint64_t) { return true; };
    check(!mappings.map(*engine,{.rdi=slot,.rsi=0x100000,.rdx=0x32,.rcx=0x10},all,all));
    auto write = [&](Word address, std::span<const Word> words) {
        engine->write(address,{reinterpret_cast<const uint8_t*>(words.data()),words.size_bytes()});
    };
    auto owned = [&](uint64_t at, size_t size, bool) { return mappings.owns_virtual(at,size); };
    auto kernel = generated_copy_program(true,32);
    std::array<Word,28> meta{};
    meta[0] = 0x34333231;
    meta[1] = 0x18;
    meta[8] = 64;
    meta[16] = sizeof(meta);
    meta[17] = Word(4*kernel.size());
    meta[23] = 2;
    meta[24] = 0x20c;
    meta[26] = 0x20d;
    write(header,meta);
    write(code,kernel);
    services::ScopedShader shaders;
    check(!shaders.create(engine->memory(),slot+8,header,code,owned));

    // The SH table supplies the two destination pointer words. The direct
    // bank supplies the other twelve. T# starts in the unused last CB lane.
    const std::array<Word,18> sh{0x20c,code>>8,0x20d,0,0x212,9,0x213,0xb9c,
        0x207,8,0x208,8,0x209,1,0x24c,constants+44,0x24d,0};
    write(table,sh);
    std::array<Word,19> args{0,0,1,0,0,0,0,0,128,128,1,
        target>>8,0xc2200000,0x1fc01f,0xd1b003ac,1,0x700070,0x6b0000,out_keys>>16};
    write(constants,args);
    gpu::SubmissionCapture input{gpu::Origin::live,1,1,0x100,{dcb,{}},{},{},{}};
    input.commands.words = {
        0xc0036300,table,0,0x80000000,9,
        0xc00c7600,0x240,source>>8,0xc2200000,0x1fc01f,0x91b003ac,0,0x700070,
        0x6b0000,in_keys>>16,constants,0x100000,3,0x4dfac,
        0xc0031500,16,16,1,0x41,0xc0004600,0x407,
        0xc0065800,0,UINT32_MAX,0xff,0,0,0x19,0x103c0,
        0xc0021018,4,1,0,0xc0002f00,1,0xc0012600,indices,0,0xc0001300,3,
        0xc0017a00,0x20000243,0x401,0xc0033500,3,0,3,0,
        0xc004105c,4,1,1,0,0,0xc0064900,0x528,0x42000000,label,0,42,0,0};
    write(dcb,input.commands.words);
    engine->write(source,std::vector<uint8_t>(2*tile,0x37));
    engine->write(in_keys,std::vector<uint8_t>(512,0xff));
    engine->write(target,std::vector<uint8_t>(4*tile,0x99));
    engine->write(out_keys,std::vector<uint8_t>(1024,0));
    auto read = [&](Word address) {
        std::array<uint8_t,1> b{};
        engine->read(address,b);
        return b.front();
    };
    // Fill the bounded diagnostic projection with unrelated UC tables.
    // Both dispatches then depend entirely on immutable overflow inputs.
    {
        constexpr Word stream = base+0xb0000, lists = base+0x1100;
        constexpr Word store_header = base+0xb000, store_code = base+0xc000, rgba = base+0xd000;
        const std::array<Word,15> store{
            0xd7460004,12|(131<<9)|(256<<18),0xf4280404,125u<<25,
            0xd7460005,13|(131<<9)|(257<<18),0x7e0c020e,0xbf8cc07f,
            0x7e000210,0x7e020211,0x7e040212,0x7e060213,0xf0200f28,4,0xbf810000};
        meta[17] = sizeof(store);
        write(store_header,meta);
        write(store_code,store);
        write(rgba,std::array<Word,4>{0x3f800000,0,0,0x3f800000});
        check(!shaders.create(engine->memory(),slot+16,store_header,store_code,owned));
        gpu::SubmissionCapture root{gpu::Origin::live,1,2,0x100,{stream,{}}};
        auto& words = root.commands.words;
        for (Word i=0; i<gpu::max_submission_resources; ++i)
            words.insert(words.end(),{0xc0036400,lists+8*i,0,0x80000000,1});
        const auto first = words.size()+19;
        words.insert(words.end(),input.commands.words.begin(),input.commands.words.begin()+24);
        words.insert(words.end(),{0xc0027600,0x20c,store_code>>8,0,0xc0017600,0x213,0xb98,
            0xc00c7600,0x240,display>>8,0xc3800000,(127u<<14)|31,0xd1b00f2e,
            0,0,0,0,rgba,16<<16,1,0x4dfac});
        const std::array offsets{first,words.size()};
        words.insert(words.end(),{0xc0031500,16,16,1,0x41});
        write(stream,words);
        write(desc,std::array<Word,4>{stream,0,Word(words.size()),0});
        services::ScopedVm vm;
        const auto inventory = IndexedLiveInventory::capture(*engine,mappings,shaders,root,desc,vm,true);
        const auto& frame = inventory.diagnostic();
        check(frame.resources.size()==gpu::max_submission_resources && frame.resources.back().address<header);
        auto verify = [&](auto pair) { return shaders.verified_program(engine->memory(),pair,owned); };
        auto denied = [&](std::string_view reason, auto action) {
            try { action(); }
            catch (const gpu::Error& e) { check(reason==e.reason); return; }
            catch (const std::runtime_error& e) { check(reason==e.what()); return; }
            check(false);
        };
        // The first projection lacks even the last SH register table.
        denied("indexed_dependency_overflow",[&] { (void)inventory.independent_graphics(); });
        {
            auto small = root;
            auto& packet = small.commands.words;
            packet.erase(packet.begin(),packet.begin()+10);
            // An ordinary WAIT reuses part of the dispatch constants.
            // Keep the complete backing even on a cache hit. Program and
            // other compute-only inputs stay in the checked inventory.
            packet.insert(packet.end(),{0xc0053c00,0x13,constants+4,0,0,UINT32_MAX,0x19});
            write(stream,packet);
            write(desc,std::array<Word,4>{stream,0,Word(packet.size()),0});
            const auto full = IndexedLiveInventory::capture(*engine,mappings,shaders,small,desc,vm,true);
            const auto& projection = full.diagnostic();
            check(!full.independent_graphics().overflow.empty());
            check(projection.resources.size()==gpu::max_submission_resources);
            check(std::ranges::any_of(projection.resources,[&](const auto& r) {
                return r.address==constants && r.bytes.size()>=48;
            }));
            check(std::ranges::none_of(projection.resources,[&](const auto& r) {
                return r.address==header || r.address==store_code;
            }));
            const std::array projected_offsets{offsets[0]-10,offsets[1]-10};
            auto projected = capture_indexed_work(full,projected_offsets,verify);
            check(projected.launches.size()==2 && projected.launches.front().copy);
            write(stream,words);
            write(desc,std::array<Word,4>{stream,0,Word(words.size()),0});
        }
        denied("missing_range",[&] { capture_indexed_work(frame,offsets,verify); });
        denied("invalid_indexed_table",[&] { inventory.table(table,8); });
        denied("invalid_indexed_compute_state",[&] {
            capture_indexed_compute(inventory,offsets,prefix,true);
        });
        denied("missing_indexed_compute_operand",[&] {
            capture_indexed_work(inventory,offsets,[&](auto pair) {
                auto result = verify(pair);
                check(bool(result));
                result->sizes.code -= 4;
                return result;
            });
        });
        denied("unverified_scoped_copy_shader",[&] {
            capture_indexed_work(inventory,offsets,[](auto) { return std::optional<services::Shader::Program>{}; });
        });
        write(store_header,std::array<Word,1>{0});
        denied("unverified_indexed_compute",[&] { capture_indexed_work(inventory,offsets,verify); });
        write(store_header,std::array<Word,1>{meta.front()});
        auto work = capture_indexed_work(inventory,offsets,verify);
        check(work.launches.size()==2 && work.launches[0].copy && !work.launches[1].copy);
        ScopedWriteSet journal(*engine,mappings,inventory,desc,&vm,owned);
        denied("mismatched_indexed_inventory",[&] {
            work.stage(*engine,mappings,root,journal,first);
        });
        for (auto offset : offsets) work.stage(*engine,mappings,frame,journal,offset);
        std::vector<uint8_t> color(4*tile), pixels(tile);
        journal.read_ordered_image(target,color);
        journal.read_ordered_image(display,pixels);
        check(color.back()==0x37 && pixels[2]==255 && pixels.back()==255);
        check(read(target)==0x99 && read(display)==0);
        // The original descriptor is an interior operand of a merged
        // snapshot. Any late change must abort both private outputs.
        write(constants+44,std::array<Word,1>{0});
        denied("stale_indexed_dependency",[&] { journal.commit(); });
        write(constants,args);
        check(read(target)==0x99 && read(target+4*tile-1)==0x99 && read(display+2)==0);
        auto fresh = capture_indexed_work(inventory,offsets,verify);
        ScopedWriteSet publish(*engine,mappings,inventory,desc,&vm,owned);
        for (auto offset : offsets) fresh.stage(*engine,mappings,frame,publish,offset);
        publish.commit();
        check(read(target+4*tile-1)==0x37 && read(out_keys)==0xff && read(display+2)==255);
        engine->write(target,std::vector<uint8_t>(4*tile,0x99));
        engine->write(out_keys,std::vector<uint8_t>(1024));
        engine->write(display,std::vector<uint8_t>(tile));
    }
    auto run = [&](bool fail_draw, size_t budget = 8u << 20) {
        auto capture = input;
        check(scoped_queue_work(capture,false) == ScopedQueueWork::indexed);
        const auto [draw,copy] = scoped_feedback_offsets(capture);
        ScopedResourceState state;
        const auto deps = resource_detail::Snapshotter(*engine,mappings,capture,shaders,state,nullptr)
                              .indexed_dependencies(draw,copy);
        check(deps.missing.empty() && deps.overflow.empty());
        const auto plan = plan_scoped_indexed(capture);
        check(plan.dispatches.size() == 1 && plan.draws.size() == 1);
        auto work = capture_indexed_work(capture,plan.dispatches,[&](auto pair) {
            return shaders.verified_program(engine->memory(),pair,owned);
        });
        work.budget = budget;
        ScopedWriteSet journal(*engine,mappings,capture,desc);
        // Observe the draw boundary without issuing GPU work. Both planes
        // must be forwarded together while guest storage is still untouched.
        struct Draw final : gpu::metal::OrderedRuns {
            Draw() : OrderedRuns(Route::shared) {}
            size_t seen{};
            void append(size_t n) override { seen += n; }
            std::vector<uint8_t> finish() override {
                check(seen == 1);
                return std::vector<uint8_t>(128*128*4,0x45);
            }
        };
        auto pixels = stage_ordered_color(plan,journal,gpu::rgba_tiles(display,128,128),
            []{return 1ull;},[&](size_t offset) {
                work.stage(*engine,mappings,capture,journal,offset);
            },[&](auto original) {
                check(original.size() == tile && work.next == 1);
                std::vector<uint8_t> color(4*tile), keys(1024);
                journal.read_ordered_image(target,color);
                journal.read_ordered_image(out_keys,keys);
                check(color[3*tile-1] == 0 && color[3*tile] == 0x37 && color.back() == 0x37);
                check(std::ranges::all_of(keys,[](auto v){return v == 0xff;}));
                check(read(target) == 0x99 && read(out_keys) == 0 && read(label) == 0);
                if (fail_draw) throw std::runtime_error("draw_aborted");
                return std::make_unique<Draw>();
            });
        check(!pixels.empty() && read(display) == 0);
        journal.commit();
    };
    auto reject = [&](std::string_view reason, bool fail_draw = false) {
        try { run(fail_draw); }
        catch (const std::runtime_error& e) {
            check(reason == e.what() && read(target) == 0x99 && read(out_keys) == 0 && read(label) == 0);
            return;
        }
        check(false);
    };
    // Use the real folded dispatch offset. Neither a budget failure nor
    // a split color plane may publish a label or leak an operand address.
    auto allocation_error = [&](size_t budget, std::string_view reason, std::string_view plane, size_t bytes) {
        try { run(false,budget); check(false); }
        catch (const gpu::Error& e) {
            check(e.reason == reason && e.stage == plane && e.offset == 19 && !e.address && e.bytes == bytes);
            check(read(target) == 0x99 && read(out_keys) == 0 && read(label) == 0);
        }
    };
    allocation_error(4*tile, "scoped_copy_batch_budget", "dcc_target_planes", 4*tile+1024);
    args[11] = (base + 0xe0000) >> 8;
    write(constants,args);
    allocation_error(8u << 20, "scoped_copy_unmapped_range", "dcc_target_color", 4*tile);
    engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(uint64_t(base+0x100000)));
    check(!mappings.map(*engine,{.rdi=slot,.rsi=2*tile,.rdx=0x32,.rcx=0x10,.r8=0x200000},all,all));
    allocation_error(8u << 20, "scoped_copy_split_mapping", "dcc_target_color", 4*tile);
    args[11] = target >> 8;
    write(constants,args);
    reject("draw_aborted",true);
    engine->write(in_keys,std::array<uint8_t,1>{0});
    reject("unsupported_scoped_copy_dcc_keys");
    engine->write(in_keys,std::array<uint8_t,1>{0xff});
    args[2] = 2;
    write(constants,args);
    reject("invalid_scoped_copy_extent");
    args[2] = 1;
    write(constants,args);
    write(code,std::array<Word,1>{0xe01c2000});
    reject("unsupported_scoped_copy_shader");
    write(code,kernel);
    run(false);
    check(read(target) == 0 && read(target+3*tile) == 0x37 && read(out_keys) == 0xff && read(label) == 42 &&
          read(display) == 0x45);

    // Run the same registered kernel through the standalone queue. Here
    // all fourteen user words are inline and only program state is indirect.
    auto& w = input.commands.words;
    w = {0xc0064900,0x6000528,0x60000000,label+8,0,0,0,0,
         0xc0036300,table,0,0x80000000,7,
         0xc00e7600,0x240,source>>8,0xc2200000,0x1fc01f,0x91b003ac,0,0x700070,
         0x6b0000,in_keys>>16,constants,0x100000,3,0x4dfac,constants+44,0};
    append_copy_barrier(w,dcb,0);
    w.insert(w.end(),{0xc0031500,16,16,1,0x41});
    append_copy_barrier(w,dcb,0);
    w.insert(w.end(),{0xc0064900,0x6000528,0x60000000,label+16,0,0,0,0,
                      0xc0064900,0x6000528,0x40000000,label+24,0,9,0,0});
    write(dcb,w);
    check(scoped_queue_work(input,false) == ScopedQueueWork::copy);
    ScopedQueueRegisters registers;
    services::ScopedVm vm;
    auto standalone = [&] {
        auto capture = input;
        write(constants,args);
        return execute_scoped_copy(*engine,mappings,shaders,registers,capture,desc,
                                   []{return 7ull;},owned,vm);
    };
    // Both failures occur after staging the first timestamp. The second
    // has valid group counts and coordinates but an unsupported mip layout.
    auto aborted = [&](std::string_view reason) {
        try { standalone(); check(false); }
        catch (const std::runtime_error& e) { check(reason == e.what()); }
        check(read(label+8) == 0 && read(label+16) == 0 && read(label+24) == 0 &&
              !registers.present[0] && read(source) == 0x37 && read(target+tile) == 0 &&
              read(target+3*tile) == 0x37 && read(out_keys) == 0xff);
    };
    args[2] = 0;
    args[11] = source>>8;
    aborted("invalid_scoped_copy_overlap");
    args[11] = target>>8;
    args[16] ^= 0x10;
    aborted("unsupported_scoped_copy_dcc_layout");
    args[16] ^= 0x10;
    const auto result = standalone();
    check(result.waits == 2 && result.acquires == 2 && result.releases == 5);
    check(read(label+8) == 7 && read(label+16) == 7 && read(label+24) == 9 &&
          read(target) == 0 && read(target+tile) == 0x37 && read(target+3*tile) == 0x37 &&
          read(out_keys) == 0xff && registers.present[12] && registers.words[12] == constants+44);
}
}
