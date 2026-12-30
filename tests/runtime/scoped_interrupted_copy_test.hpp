#pragma once

#include "scoped_copy_plan.hpp"
#include "scoped_copy_program_test.hpp"
#include "scoped_indexed_passes.hpp"
#include "scoped_indexed_raster_queue.hpp"
#include "scoped_indexed_work.hpp"

namespace {
// The first variant embeds the 175-word reproducer between a topology setup
// and another draw. The second changes the prefix, restore packet lengths,
// shader register allocation and output view. Both execute the generated copy.
void interrupted_copy_test(bool array) {
    using W = uint32_t;
    constexpr W slot = 0x100000, root = 0x1000000, child = root+0x1000, packet = root+0x2000;
    constexpr W header = root+0x3000, code = root+0x4000, table = root+0x5000, indices = root+0x6000;
    constexpr W constants = root+0x7000, target = root+0x7100, label = root+0x8000;
    constexpr W tile = 65536, source = root+tile, output = root+6*tile;
    auto engine = cpu::unicorn();
    engine->map(slot,16384,6);
    engine->protect_data(slot,16384,6);
    engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(uint64_t(root)));
    services::ScopedMap mappings;
    auto all = [](auto,auto) { return true; };
    check(!mappings.map(*engine,{.rdi=slot,.rsi=16*tile,.rdx=0x32,.rcx=0x10},all,all));
    auto write = [&](W address, std::span<const W> words) {
        engine->write(address,{reinterpret_cast<const uint8_t*>(words.data()),words.size_bytes()});
    };
    auto read = [&](W address) {
        std::array<uint8_t,4> bytes;
        engine->read(address,bytes);
        return std::bit_cast<W>(bytes);
    };
    auto owned = [&](uint64_t address, size_t bytes, bool) { return mappings.owns_virtual(address,bytes); };
    services::ScopedVm vm;
    services::ScopedShader shaders;
    const auto program = generated_copy_program(array,array ? 48 : 32);
    std::array<W,28> meta{0x34333231,0x18};
    meta[8]=64; meta[16]=sizeof(meta); meta[17]=W(program.size()*4);
    meta[23]=2; meta[24]=0x20c; meta[26]=0x20d;
    write(header,meta);
    write(code,program);
    check(!shaders.create(engine->memory(),slot+8,header,code,owned));
    write(table,std::array<W,20>{0x20c,code>>8,0x20d,0,0x212,9,0x213,copy_resource2,
        0x207,8,0x208,8,0x209,1,0x204,0,0x205,0,0x206,0});
    write(indices,std::array<W,3>{0x10000,0x20002,1});
    write(constants,std::array<W,12>{0,0,W(array),0,0,0,0,0,128,128,1,0});
    const W format = array ? 0xc4b00000 : 0xc0b00000;
    const W layout = array ? 0x90900fac : 0x90900204;
    const W plane = array ? 4*tile : tile;
    const W destination = output+(array ? plane : 0);
    write(target,std::array<W,8>{output>>8,format,0x1fc01f,layout|(array ? 0x40000000u : 0),
                                W(array),0x700000,0,0});
    engine->write(source,std::vector<uint8_t>(plane,0x37));

    std::vector<W> w;
    auto add = [&](std::initializer_list<W> words) { w.insert(w.end(),words); };
    if (array) add({0xc0039f00,0,0,0x80000000,0,0xc0017600,0xc,7});
    add({0xc0017a00,0x10000242,4,0xc0017900,0x24a,0});
    const auto fragment = w.size();
    add({0xc0002f00,1,0xc0012600,indices,0,0xc0001300,6,0xc0017a00,0x20000243,0x400});
    const auto first = w.size();
    add({0xc0033500,6,0,6,0,0xc0036300,table,0,0x80000000,10});
    const std::array<W,4> descriptor{constants,16<<16,3,0x4dfac};
    // The initial constants are invalid. Even the grid-shaped word is just data.
    std::array<W,16> bank{0xc00e7600,0x240,source>>8,format,0x1fc01f,layout,0,0x700000,0,0,
                          0,0,0xc0031500,0,target,0};
    w.insert(w.end(),bank.begin(),bank.end());
    const auto cut = w.size()+8;
    std::vector<W> restore{0xc0036300,0,0,0x80000000,0};
    restore.insert(restore.end(),bank.begin(),bank.end());
    const auto graphics = cut+restore.size();
    const W count = array ? 3 : 30;
    restore.insert(restore.end(),{0xc0007600u|(count<<16),0xc});
    restore.resize(restore.size()+count,0xc0031500);
    restore.insert(restore.end(),{0xc0087600,0x8c});
    restore.resize(restore.size()+8,0xc00c3f00);
    const auto scratch = cut+restore.size();
    std::ranges::copy(descriptor,bank.begin()+10);
    auto append_work = [&](auto& words, W base, size_t start) {
        append_copy_barrier(words,base,0,restore,start);
        words.insert(words.end(),bank.begin(),bank.end());
        const auto grid = words.size();
        words.insert(words.end(),{0xc0031500,16,16,1,0x41});
        append_copy_barrier(words,base,0,{},start);
        const auto second = words.size();
        words.insert(words.end(),{0xc0033500,6,0,6,0});
        append_copy_barrier(words,base,0,{},start);
        words.insert(words.end(),{0xc0064900,0x528,0x40000000,label,0,42,0,0});
        return std::pair{grid,second};
    };
    auto contiguous = w;
    append_work(contiguous,root,0);
    const auto [grid,second] = append_work(w,child,cut);
    check(cut == fragment+44 && grid == fragment+(array ? 143 : 170));
    const std::array<W,14> link{0xc00c3f00,1,0,0,0,0,0,0,child,0,W(w.size()-cut),0,0,0};
    gpu::SubmissionCapture input{gpu::Origin::live,1,1,0x100,{root,{w.begin(),w.begin()+cut}}};
    input.commands.words.insert(input.commands.words.end(),link.begin(),link.end());
    write(root,input.commands.words);
    write(child,std::span(w).subspan(cut));
    write(packet,std::array<W,4>{root,0,W(input.commands.words.size()),0});
    const auto inventory = IndexedLiveInventory::capture(*engine,mappings,shaders,input,packet,vm,true,0,0,
        owned,IndexedCommandChain::capture(*engine,mappings,input,packet));
    const auto& frame = inventory.diagnostic();
    check(frame.commands.words == w && inventory.chain() &&
          std::ranges::equal(inventory.chain()->independent_link(),link));
    (void)IndexedRasterQueue::initial().pending(inventory);
    auto flat = frame;
    flat.commands.words = contiguous;
    const auto control = plan_scoped_indexed(flat);
    check(control.draws == std::vector<size_t>{first,second} &&
          control.dispatches == std::vector<size_t>{grid} && control.sync.waits == 3 &&
          control.sync.dma == 3 && control.sync.acquires == 3 && control.sync.releases == 4);
    auto scan = [](const auto& capture, const auto& tail, bool preliminary) {
        const auto chain = IndexedCommandChain::compiler_tail(capture.commands,tail);
        return scoped_detail::scan_indexed(capture,preliminary,nullptr,&chain);
    };
    auto pre = frame;
    pre.resources.clear();
    const auto plan = plan_scoped_indexed(inventory);
    for (const auto& p : {plan,scan(pre,link,true),scan(frame,link,false)}) {
        check(p.draws == control.draws && p.dispatches == control.dispatches && !p.offscreen_draw &&
              p.effects.size() == control.effects.size());
        for (size_t i=0; i<p.effects.size(); ++i) {
            const auto& a = p.effects[i];
            const auto& b = control.effects[i];
            const auto physical = b.address && b.address != label ? child+(b.address-root)-4*cut : b.address;
            check(a.kind == b.kind && a.offset == b.offset && a.length == b.length &&
                  a.address == physical && a.value == b.value && a.mask == b.mask);
        }
    }
    auto reduce = [&](const auto& capture) {
        std::vector<IndexedPassBindings> draws;
        scoped_indexed_draws(capture,0,0,0,0,0,nullptr,plan.dispatches,nullptr,&draws);
        return draws;
    };
    const auto passes = reduce(frame), expected = reduce(flat);
    check(passes.size() == 2 && expected.size() == 2 && passes[1].sh.at(0xc) == 0xc0031500 &&
          passes[1].sh.at(0x8c) == 0xc00c3f00 && passes[1].sh.at(0x248) == constants);
    for (size_t i=0; i<passes.size(); ++i)
        check(passes[i].draw == control.draws[i] && passes[i].sh == expected[i].sh &&
              passes[i].uc == expected[i].uc && passes[i].cx == expected[i].cx);

    auto verify = [&](auto pair) { return shaders.verified_program(engine->memory(),pair,owned); };
    auto rejected = [](auto action, std::string_view reason = {}) {
        try { action(); }
        catch (const gpu::Error& e) { check(reason.empty() || reason == e.reason); return; }
        check(false);
    };
    for (const auto& [index,value] : std::array<std::pair<size_t,W>,8>{{
             {cut+1,table},{cut+2,1},{cut+3,0},{cut+4,1},{cut+6,0x243},
             {graphics+1,0x2b},{cut-3,0x410},{first+6,0}}}) {
        auto bad = frame;
        bad.commands.words[index] = value;
        for (bool preliminary : {true,false}) rejected([&] { scan(bad,link,preliminary); });
        bad.commands.words = contiguous;
        bad.commands.words[index] = value;
        rejected([&] { plan_scoped_indexed(bad); });
    }
    // Preserve all physical scratch addresses while removing the program
    // table and its bank. Restores alone cannot authorize the launch.
    auto unbound = flat;
    unbound.commands.words.erase(unbound.commands.words.begin()+first+5,unbound.commands.words.begin()+cut-8);
    unbound.commands.address += (flat.commands.words.size()-unbound.commands.words.size())*4;
    rejected([&] { plan_scoped_indexed(unbound); });
    auto alias = frame;
    alias.resources.push_back({child+4,std::vector<uint8_t>(4)});
    rejected([&] { scan(alias,link,false); },"indexed_segment_input_alias");
    auto broken = frame;
    broken.commands.words[second+3] = 0;
    std::vector<IndexedPassBindings> unpublished;
    try {
        scoped_indexed_draws(broken,0,0,0,0,0,nullptr,plan.dispatches,nullptr,&unpublished);
        check(false);
    } catch (const std::runtime_error&) { check(unpublished.empty()); }
    rejected([&] { scan(flat,link,true); }); // Internally consistent labels in the wrong segment.
    rejected([&] { plan_scoped_indexed(frame); });
    for (const auto& [index,value] : std::array<std::pair<size_t,W>,4>{{
             {8,root+4},{10,W(w.size()-scratch-10)},{10,link[10]+1},{11,1}}}) {
        auto bad = link;
        bad[index] = value;
        rejected([&] { scan(frame,bad,true); });
    }
    for (auto end : {scratch+46,grid+4,second+4}) {
        auto bad = frame;
        bad.commands.words.resize(end);
        auto truncated = link;
        truncated[10] = W(end-cut);
        rejected([&] { scan(bad,truncated,true); });
    }
    for (auto reg : {0x20cu,0x207u,0x212u}) {
        auto bad = frame;
        const auto it = std::ranges::find(bad.resources,table,&gpu::Resource::address);
        check(it != bad.resources.end());
        auto& data = it->bytes;
        for (size_t i=0; i<data.size(); i+=8) {
            W key;
            std::memcpy(&key,data.data()+i,4);
            if (key == reg || (reg == 0x20c && key == 0x20d)) data[i] = 0x11;
        }
        rejected([&] { capture_indexed_compute(bad,plan.dispatches,prefix); },"invalid_delayed_compute_state");
    }
    for (size_t field=0; field<4; ++field) {
        auto bad = frame;
        bad.commands.words[grid-6+field] = w[cut+15+field];
        rejected([&] { capture_indexed_work(bad,plan.dispatches,verify); });
    }
    const auto mark = W(child+4*(scratch-cut+1));
    for (W stale : {constants, W(child+4*(grid-cut-6)), W(root+4*(cut+8)), 0u}) {
        auto work = capture_indexed_work(inventory,plan.dispatches,verify);
        const auto& launch = work.launches.at(0);
        check(launch.copy && launch.copy->dispatch_offset == grid && launch.copy->array == array &&
              std::ranges::equal(std::span(launch.state.user).subspan(8,4),descriptor));
        ScopedWriteSet journal(*engine,mappings,inventory,packet,&vm,owned);
        std::vector<size_t> order;
        stage_indexed_passes(plan,journal,[]{return 0ull;},[&](size_t offset) {
            order.push_back(offset);
            work.stage(*engine,mappings,frame,journal,offset);
        },passes,[&](const auto& pass,size_t ordinal) {
            check(work.next == ordinal);
            order.push_back(pass.draw);
        });
        check(order == std::vector<size_t>{first,grid,second});
        check(!read(mark) && !read(label) && !read(destination));
        if (stale) {
            const auto old = read(stale);
            write(stale,std::array<W,1>{old^1});
            rejected([&] { journal.commit(); },stale == constants ? "stale_indexed_dependency" : "stale_indexed_segment");
            write(stale,std::array<W,1>{old});
            check(!read(mark) && !read(label) && !read(destination));
        } else {
            journal.commit();
            check(read(mark) == 1 && read(label) == 42 && read(destination) == 0x37373737 &&
                  !read(root+4*(scratch+1)));
        }
    }
}
}
