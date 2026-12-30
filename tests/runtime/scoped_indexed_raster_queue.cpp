#include "scoped_indexed_raster_queue.hpp"
#include "scoped_indexed_raster.hpp"
#include "scoped_graphics.hpp"
#include "scoped_indexed_live.hpp"
#include "scoped_queue.hpp"
#include "queue_completion.hpp"

#include "checkpoint/archive.hpp"
#include <array>
#include <cstdlib>
#include <filesystem>
#include <bit>
#include <cstring>
#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("indexed raster assertion " + std::to_string(line));
}

void reject(std::string_view reason, auto action, int line = __builtin_LINE()) {
    try { action(); }
    catch (const gpu::Error& error) {
        check(reason == error.reason,line);
        return;
    }
    check(false,line);
}

gpu::SubmissionCapture submission(uint32_t sequence, std::vector<uint32_t> words) {
    return {.origin=gpu::Origin::live, .queue_id=1, .sequence=sequence, .submit_pc=0x4000,
            .commands={0x10000,std::move(words)}};
}

void table(gpu::SubmissionCapture& c, uint64_t address, std::vector<uint32_t> words) {
    auto& r = c.resources.emplace_back();
    r.address = address;
    r.bytes.resize(words.size()*4);
    std::memcpy(r.bytes.data(),words.data(),r.bytes.size());
}

void checkpoint_history() {
    namespace fs = std::filesystem;
    auto path = (fs::temp_directory_path()/"indexed-cx-XXXXXX").string();
    check(mkdtemp(path.data()) != nullptr);
    struct Cleanup {
        fs::path dir;
        ~Cleanup() { std::error_code ec; fs::remove_all(dir,ec); }
    } cleanup{path};
    auto save = [&](const char* name, auto visit) {
        checkpoint::Archive{}.save((cleanup.dir/name).c_str(),{},visit);
    };
    auto load = [&](const char* name, IndexedLiveQueue& queue, uint32_t serial) {
        checkpoint::Archive{}.load((cleanup.dir/name).c_str(),{},[&](auto& ar) {
            queue.checkpoint(ar,serial);
        });
    };
    auto invalid = [&](auto action) {
        try { action(); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what())=="invalid_indexed_raster_checkpoint");
            return;
        }
        check(false);
    };
    IndexedLiveQueue live(IndexedCompilerTools{},false,{});
    IndexedLiveQueue resumed(IndexedCompilerTools{},true,{});
    auto setup = submission(1,{0xc0016900,0x205,0x246,0xc0016900,0x81,0x80000001});
    auto second = submission(2,{0xc0004600,0x407});
    auto third = submission(3,{0xc0004600,0x407});
    save("fresh",[&](auto& ar){ live.checkpoint(ar,0); });
    load("fresh",resumed,0);
    auto first = resumed.pending(setup,true);
    check(first.inherited(second).at(0x205)==0x246 && first.inherited(second).at(0x81)==0x80000001);
    live.publish(first);
    save("known",[&](auto& ar){ live.checkpoint(ar,1); });
    invalid([&]{ save("gap",[&](auto& ar){ live.checkpoint(ar,2); }); });
    invalid([&]{ load("known",resumed,2); });
    load("known",resumed,1);
    auto successor_matches = [&] {
        const auto pending = resumed.pending(second,true);
        return pending.inherited(third)==first.inherited(second);
    };
    check(successor_matches());
    reject("unverified_indexed_raster_queue",[&]{ (void)resumed.pending(third,true); });

    // Checksummed malformed payloads must leave the current queue intact.
    for (bool known : {false,true}) {
        save("bad",[&](auto& ar){
            uint32_t serial = 0;
            std::array<uint32_t,31+initial_scissors.size()> values{};
            values.front() = 1;
            ar(known,serial,values);
        });
        invalid([&]{ load("bad",resumed,0); });
        check(successor_matches());
        fs::remove(cleanup.dir/"bad");
    }
    live.retired_other(second,false);
    save("unknown",[&](auto& ar){ live.checkpoint(ar,2); });
    load("unknown",resumed,2);
    reject("unverified_indexed_raster_queue",[&]{ (void)resumed.pending(third,true); });
    resumed.suspend(3);
    save("reset",[&](auto& ar){ resumed.checkpoint(ar,3); });
    load("reset",live,3);
    auto fourth = submission(4,{0xc0004600,0x407});
    auto fifth = submission(5,{0xc0004600,0x407});
    const auto reset = live.pending(fourth,true);
    const auto initial = IndexedRasterQueue::initial();
    check(reset.inherited(fifth)==initial.inherited(setup));
    IndexedLiveQueue disabled(std::nullopt,false,{});
    save("legacy",[&](auto& ar){ disabled.checkpoint(ar,4); });
    check(fs::file_size(cleanup.dir/"legacy")==64);
}

void mixed_history() {
    using W = uint32_t;
    constexpr W base = 0x10000, slot = 0x100000, descriptor = base+0x8000, lists = base+0x9000;
    constexpr W indices = base+0xa000, cx = indices+64, sh = cx+16, uc = sh+16;
    constexpr W pred = uc+16, child = pred+16, label = child+32;
    auto engine = cpu::preparation_engine();
    auto store = [&](W address, auto value) {
        engine->write(address,std::bit_cast<std::array<uint8_t,sizeof(value)>>(value));
    };
    engine->map(slot,0x4000,6);
    store(slot,uint64_t{base});
    auto all = [](uint64_t,uint64_t) { return true; };
    services::ScopedMap mappings;
    services::ScopedShader shaders;
    services::ScopedVm vm;
    check(!mappings.map(*engine,{.rdi=slot,.rsi=0x10000,.rdx=0x32,.rcx=0x10},all,all));

    // Long pre-wait run pushes the restore, both other banks and the
    // predicate past the diagnostic projection. No shaders are executed.
    auto root = submission(1,{0xc0002f00,2,0xc0012600,indices,0,0xc0001300,12});
    auto& w = root.commands.words;
    for (W i=0; i<482; ++i) {
        store(lists+8*i,std::array<W,2>{0x243,0x400});
        w.insert(w.end(),{0xc0017600,0x8c,i,0xc0036400,lists+8*i,0,0x80000000,1,
                          0xc0033500,6,0,6,0});
    }
    store(cx,std::array<W,2>{0x205,0x240});
    store(sh,std::array<W,2>{0x205,0x123});
    store(uc,std::array<W,2>{0x205,0x456});
    store(pred,uint64_t{0});
    store(child,std::array<W,3>{0xc0016900,0x205,0x777});
    w.insert(w.end(),{0xc0039f00,cx,0,0x80000000,1,
        0xc0064900,0x528,0x60000000,label,0,0,0,0,0xc0021018,4,1,0,
        0xc0064900,0x528,0x60000000,label+8,0,0,0,0,
        0xc0004600,0x407,0xc0004600,0x410,0xc0004600,0x2e,0xc0004600,0x2c});
    const W scratch = base + 4*(w.size()+1);
    w.insert(w.end(),{
        0xc0081000,0,0,0,0,0,0,0,0,0,0xc0055000,0x40000000,0,0,scratch,0,4,
        0xc0064900,0x514,0x20000000,scratch,0,1,0,0,0xc0027904,0x342,0xc8010000,scratch,
        0xc0053c00,0x13,scratch,0,1,UINT32_MAX,0x19,0xc0017904,0x342,0xc8000000,
        0xc0065800,0x7fc0,0xfffffffe,0xff,1,0,0x19,0x103c0,
        0xc0036300,sh,0,0x80000000,1,0xc0036400,uc,0,0x80000000,1,
        0xc0017a00,0x20000243,0x401,0xc0033500,6,0,6,0,0xc0033500,6,6,6,0,
        0xc0022000,0x31100,pred,0,0xc0023f01,child,0,0x0f200003,0xc0022000,0x1100,0,0,
        0xc004105c,4,1,1,7,9,0xc0064900,0x528,0x42000000,label+16,0,42,0,0});
    store(descriptor,std::array<W,4>{base,0,W(w.size()),0});
    engine->write(base,{reinterpret_cast<const uint8_t*>(w.data()),4*w.size()});
    auto capture = [&] {
        return IndexedLiveInventory::capture(*engine,mappings,shaders,root,descriptor,vm,false);
    };
    const auto inputs = capture();
    const auto plan = plan_scoped_indexed(inputs);
    check(plan.pre_wait_count==482 && plan.draws.size()==484);
    auto queue = IndexedRasterQueue::initial();
    const auto following = submission(2,{0xc0004600,0x407});
    reject("missing_range",[&] { (void)queue.pending(inputs.diagnostic()); });
    auto next = queue.pending(inputs);
    check(next.inherited(following).at(0x205)==0x240 && queue.inherited(root).at(0x205)==0);
    reject("unverified_indexed_raster_queue",[&] { (void)next.pending(inputs); });
    for (auto address : {cx,sh,uc}) {
        // A table operand cannot authorize another pair count. A change
        // to any bank must abort even when that bank does not update CX.
        reject("invalid_indexed_table",[&] { (void)inputs.table(address,2); });
        ScopedWriteSet changed(*engine,mappings,inputs,descriptor,&vm,{});
        store(address,W{0x400});
        reject("stale_indexed_dependency",[&] { changed.commit(); });
        reject("unsupported_indexed_raster_history",[&] { (void)queue.pending(capture()); });
        store(address,W{0x205});
    }
    ScopedWriteSet stale(*engine,mappings,inputs,descriptor,&vm,{});
    store(pred,uint64_t{1}<<32);
    reject("unsupported_indexed_raster_history",[&] { (void)queue.pending(capture()); });
    reject("stale_indexed_dependency",[&] { stale.commit(); });
    check(queue.inherited(root).at(0x205)==0);
    store(pred,uint64_t{0});
    // A new transaction must derive its own successor after failure.
    store(cx+4,W{0x246});
    const auto retry = capture();
    ScopedWriteSet journal(*engine,mappings,retry,descriptor,&vm,{});
    auto staged = queue.pending(retry);
    check(queue.inherited(root).at(0x205)==0);
    journal.commit();
    queue = std::move(staged);
    check(queue.inherited(following).at(0x205)==0x246 && !engine->began_execution());
}

void initial_graphics() {
    using W = uint32_t;
    constexpr W base = 0x10000, page = 0x4000, slot = 0x100000, descriptor = base+0x200;
    constexpr W sh = base+0x300, uc = base+0x340, before = base+0x380, after = base+0x390;
    constexpr W predicate = base+0x400, skipped = base+0x410, child = base+0x500, other = base+0x600;
    constexpr W cx = base+0x700, scalar = base+0x800, label = base+0x810, output = base+0x900;
    constexpr W compute = base+0x1000, primitive = base+0x1200;
    auto engine = cpu::preparation_engine();
    auto store = [&](uint64_t address, auto value) {
        engine->write(address,std::bit_cast<std::array<uint8_t,sizeof(value)>>(value));
    };
    auto load = [&](W address) {
        std::array<uint8_t,8> bytes{};
        engine->read(address,bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    engine->map(slot,page,6);
    engine->protect_data(slot,page,6);
    store(slot,uint64_t{base});
    services::ScopedMap mappings;
    auto all = [](uint64_t,uint64_t) { return true; };
    check(!mappings.map(*engine,{.rdi=slot,.rsi=4*page,.rdx=0x32,.rcx=0x10},all,all));

    // Register both generated programs so the ordinary paused capture can
    // resolve the broadcast and the guarded auto draw, even on a false branch.
    services::ScopedShader shaders;
    auto owned = [&](uint64_t at, size_t n, bool) { return mappings.gpu_readable(*engine,at,n); };
    auto program = [&](W code, W type, auto words) {
        const auto reg = services::Shader::program_registers[type];
        std::array<W,28> header{0x34333231,0x18};
        header[8] = 96-32;
        header[16] = sizeof(header);
        header[17] = sizeof(words);
        header[22] = type << 16;
        header[23] = 2;
        header[24] = reg;
        header[26] = reg+1;
        store(code+256,header);
        store(code,words);
        check(!shaders.create(engine->memory(),slot+16,code+256,code,owned));
    };
    program(compute,0,std::array<W,9>{0xd7460000,0x04010c08,0xf4201a82,0xfa000000,0xbf8cc07f,
                                      0x7e02026a,0xe0102000,0x80000100,0xbf810000});
    program(primitive,2,std::array<W,1>{0xbf810000});
    store(sh,std::array<W,12>{0x20c,compute>>8,0x20d,0,0x207,64,0x208,1,0x209,1,0x213,0x90});
    store(uc,std::array<W,2>{0x242,4}); // Child draw inherits topology.
    store(before,std::array<W,2>{0x205,0x246});
    store(after,std::array<W,2>{0x203,0x10});
    store(cx,std::array<W,26>{0,0x60,0x200,0x70,0x202,0xcc0000,0x10,3,0x2f8,0,
                             0x12,100,0x13,200,0x14,100,0x15,200,0x1a,1,0x1b,2,0x1c,1,0x1d,2});
    store(scalar,42u);
    store(predicate,1ull<<32);
    store(skipped,uint64_t{0});
    store(other,std::array<W,3>{0xc0016900,0x205,0}); // Unscoped write must be skipped.
    constexpr auto body = std::to_array<W>({
        0xc0031068,3,0,0,0,0xc0001000,0,0xc0039f00,cx,0,0x80000000,13,
        0xc0016900,0x205,0,0xc0027600,0xc8,primitive>>8,0,0xc0012d00,3,2,
        0xc0011068,2,0,0xc0001000,0});
    store(child,body);
    auto capture = submission(1,{
        0xc0036300,sh,0,0x80000000,6,0xc0087600,0x240,output,4<<16,64,0x14204,scalar,16<<16,1,0x4dfac,
        0xc0031500,1,1,1,0x41,0xc0036400,uc,0,0x80000000,1,0xc0039f00,before,0,0x80000000,1,
        0xc0022000,0x31100,predicate,0,0xc0023f01,child,0,0x0f200000|W(body.size()),0xc0022000,0x1100,0,0,
        0xc0022000,0x31100,skipped,0,0xc0023f01,other,0,0x0f200003,0xc0022000,0x1100,0,0,
        0xc0039f00,after,0,0x80000000,1,0xc0021018,7,2,0,0xc004105c,7,2,1,13,0,
        0xc0064900,0x528,0x42000000,label,0,77,0,0});
    const auto& words = capture.commands.words;
    store(descriptor,std::array<uint64_t,2>{base,words.size()});
    engine->write(base,{reinterpret_cast<const uint8_t*>(words.data()),words.size()*4});
    std::vector<ScopedDispatchState> dispatches;
    capture_scoped_state(*engine,mappings,shaders,descriptor,capture,owned,&dispatches);
    const auto units = plan_scoped_graphics(words,base);
    const auto fresh = IndexedRasterQueue::initial();
    const auto next = submission(2,{0xc0004600,0x407});
    const auto initial = fresh.inherited(capture);
    auto expected = initial;
    expected[0x205] = 0x246;
    expected[0x203] = 0x10;
    auto exercise = [&](const auto& input, W stale) {
        for (const auto& r : input.resources) engine->write(r.address,r.bytes);
        store(label,UINT64_MAX);
        store(output,UINT64_MAX);
        auto queue = fresh;
        ScopedWriteSet journal(*engine,mappings,input,descriptor);
        auto pending = queue.pending_initial(input,journal);
        check(!journal.size() && pending.inherited(next) == expected);
        const auto frame = stage_scoped_graphics(input,units,dispatches,journal,[] { return uint64_t{}; });
        check(frame.handle == 7 && frame.index == 2 && frame.sync.interrupt && journal.size() == 2);
        check(queue.inherited(input) == initial && load(label) == UINT64_MAX && load(output) == UINT64_MAX);
        if (stale) store(stale,0xdeadbeefu);
        try {
            journal.commit();
            queue = std::move(pending);
        } catch (const std::runtime_error& e) {
            check(stale && std::string_view(e.what()) == "stale_scoped_commands");
            check(queue.inherited(input) == initial && load(label) == UINT64_MAX && load(output) == UINT64_MAX);
            return;
        }
        check(!stale && queue.inherited(next) == expected && load(label) == 77 && load(output) == 0x2a0000002aull);
    };
    reject("unsupported_indexed_raster_history",[&] { (void)fresh.pending(capture); });
    for (W stale : {0u,child+4,predicate+4,skipped,sh,uc+4,cx+4,after+4}) exercise(capture,stale);
    auto untaken = capture;
    auto resource = [](auto& input,W at) -> auto& {
        auto it = std::ranges::find(input.resources,at,&gpu::Resource::address);
        check(it != input.resources.end());
        return it->bytes;
    };
    resource(untaken,predicate).assign(8,0);
    exercise(untaken,0);
    exercise(untaken,predicate);

    // The fresh executor can prove the taken call. A generic post-retire
    // observation of this same parent would invalidate its successor.
    check(scoped_queue_work(capture,true) == ScopedQueueWork::initial);
    check(scoped_queue_work(capture,false) != ScopedQueueWork::initial);
    const auto third = submission(3,{0xc0004600,0x407});
    const auto probe = submission(1,{0xc0004600,0x407});
    for (std::string_view mode : {"commit","stale","disabled","resume","unproved","stage_error"}) {
        auto input = capture;
        // An untracked CX offset is legal for the ordinary executor but
        // cannot be used as evidence by the stricter history observer.
        if (mode=="unproved") {
            const W reg = 0x400;
            std::memcpy(resource(input,after).data(),&reg,sizeof(reg));
        }
        for (const auto& r : input.resources) engine->write(r.address,r.bytes);
        store(label,UINT64_MAX);
        store(output,UINT64_MAX);
        IndexedLiveQueue live(mode=="disabled" ? std::nullopt : std::optional{IndexedCompilerTools{}},
                              mode=="resume",{});
        ScopedWriteSet journal(*engine,mappings,input,descriptor);
        auto candidate = live.pending_initial(input,journal);
        QueueCompletion completions(3);
        bool flipped = false;
        try {
            auto states = std::span(dispatches);
            if (mode=="stage_error") states = states.first(0);
            auto frame = stage_scoped_graphics(input,units,states,journal,[] { return uint64_t{}; });
            if (mode=="stale") store(predicate,uint64_t{0});
            auto ticket = completions.reserve(frame.index);
            completions.publish(ticket,[&] {
                journal.commit();
                live.publish(std::move(candidate));
            },[&](W index) { check(index==2); flipped=true; });
        } catch (const std::runtime_error& error) {
            const auto reason = std::string_view(error.what());
            check((mode=="stale" && reason=="stale_scoped_commands") ||
                  (mode=="stage_error" && reason=="unsupported_scoped_graphics_state"));
            check(!flipped && load(label)==UINT64_MAX && load(output)==UINT64_MAX);
            check(completions.reserve(2).slot_ticket==1);
            const auto prior = live.pending(probe,true);
            check(prior.inherited(next)==initial);
            continue;
        }
        check(flipped && load(label)==77 && load(output)==0x2a0000002aull);
        check(completions.reserve(2).slot_ticket==2);
        if (mode=="commit") {
            const auto following = live.pending(next,true);
            check(following.inherited(third)==expected);
            reject("unverified_indexed_raster_queue",[&] { (void)live.pending(probe,true); });
        } else if (mode!="disabled") {
            check(mode=="resume" || mode=="unproved");
            reject("unverified_indexed_raster_queue",[&] { (void)live.pending(next,true); });
        }
    }

    // A valid decoded table outside the queue's mapped ownership fails
    // while pinning. That journal error cannot become optional history.
    {
        auto unowned = capture;
        constexpr W outside = 0x900000;
        auto& root = unowned.commands.words;
        auto at = std::ranges::find(root,after);
        check(at!=root.end());
        *at=outside;
        auto table = std::ranges::find(unowned.resources,after,&gpu::Resource::address);
        check(table!=unowned.resources.end());
        table->address=outside;
        IndexedLiveQueue live(IndexedCompilerTools{},false,{});
        ScopedWriteSet journal(*engine,mappings,unowned,descriptor);
        try {
            (void)live.pending_initial(unowned,journal);
            check(false);
        } catch (const std::runtime_error& error) {
            check(std::string_view(error.what())=="invalid_scoped_image_input");
        }
    }

    auto invalid = [&](auto change, int line = __builtin_LINE()) {
        auto bad = capture;
        change(bad);
        const auto& root = bad.commands.words;
        engine->write(base,{reinterpret_cast<const uint8_t*>(root.data()),root.size()*4});
        for (const auto& r : bad.resources) engine->write(r.address,r.bytes);
        ScopedWriteSet journal(*engine,mappings,bad,descriptor);
        try { (void)fresh.pending_initial(bad,journal); }
        catch (const gpu::Error&) {
            check(!journal.size() && fresh.inherited(capture) == initial,line);
            return;
        }
        check(false,line);
    };
    for (W missing : {child,predicate,cx,uc})
        invalid([&](auto& bad) { std::erase_if(bad.resources,[&](const auto& r) { return r.address == missing; }); });
    invalid([&](auto& bad) { resource(bad,child).resize(sizeof(body)+4); });
    invalid([&](auto& bad) { resource(bad,child).resize(sizeof(body)-4); });
    invalid([&](auto& bad) {
        // Inherited PS prevents the no-op draw even inside a balanced scope.
        const std::array<W,4> pixel{8,primitive>>8,9,0};
        std::memcpy(resource(bad,sh).data(),pixel.data(),sizeof(pixel));
    });
    const auto branch = std::ranges::find(units,ScopedGraphicsUnit::conditional,&ScopedGraphicsUnit::kind);
    check(branch != units.end() && branch->offset+24 <= words.size());
    const auto first = branch->offset;
    invalid([&](auto& bad) {
        // A second taken call needs its own proof, even to the same valid IB.
        auto& root = bad.commands.words;
        std::copy_n(root.begin()+first,12,root.begin()+first+12);
    });
    invalid([&](auto& bad) {
        // Bound expansion across the entire submission, including repeated
        // references to the same small immutable table in one child.
        std::vector<W> large(body.begin(),body.begin()+7);
        for (size_t i = 0; i < 2200; ++i) large.insert(large.end(),body.begin()+7,body.begin()+12);
        large.insert(large.end(),body.begin()+12,body.end());
        bad.commands.words[first+5] = base+page;
        bad.commands.words[first+7] = 0x0f200000 | W(large.size());
        table(bad,base+page,std::move(large));
    });
    invalid([](auto& bad) { bad.queue_id = 2; });
    invalid([](auto& bad) { bad.sequence = 2; });
    auto replace = [&](size_t at, std::initializer_list<W> packet, int line = __builtin_LINE()) {
        invalid([&](auto& bad) {
            check(at+packet.size() <= body.size());
            std::memcpy(resource(bad,child).data()+4*at,packet.begin(),4*packet.size());
        },line);
    };
    replace(7,{0xc0031068,3,0,0,0}); // Nested push.
    replace(1,{1}); // Save without clearing CX.
    replace(15,{0xc0023f01,other,0,0x0f200003});
    replace(21,{0x22}); // Unsupported draw initiator.
    replace(22,{0xc0011000,0,0}); // No pop.
    replace(23,{1});
    replace(19,{0xc0011068,2,0,0xc0016900,0x205,0}); // CX after pop.
    check(!engine->began_execution());
}
}

int main() try {
    checkpoint_history();
    initial_graphics();
    mixed_history();
    // Apply direct and indirect CX in issue order. SH and UC can name
    // identical offsets and even contain header-shaped data.
    auto setup = submission(1,{
        0xc0036900,0x203,0x10,0x01080000,0x240,
        0xc0039f00,0x20000,1,0x80000000,6,
        0xc0017600,0x8c,0xc0039f00,
        0xc0036400,0x30000,0,0x80000000,1,
        0xc0046900,0x10f,0x42000000,0x42000000,0xc1800000,0x41800000,
        0xc0016900,0x95,0x200030});
    table(setup,0x100020000ull,{0x205,0x242,0x205,0x246,0x2d5,0x02002000,
                               0x95,0x200020,0x318,0xdead,0x8e,15});
    table(setup,0x30000,{0x8c,0});
    const auto fresh = IndexedRasterQueue::initial();
    auto queue = fresh.pending(setup);
    check(fresh.inherited(setup).at(0x205) == 0);
    auto second = submission(2,{0xc0039f00,0,0,0x80000000,0,0xc0017600,0x8c,0});
    const auto& inherited = queue.inherited(second);
    check(!inherited.contains(0x318) && !inherited.contains(0x8e));
    IndexedPassBindings pass{.draw=19,.index={.count=3},.cx={{0x8e,15},{0x8f,15},{0x1c5,4}},
                             .uc={{0x242,4}}};
    pass.cx.insert(initial_scissors.begin(),initial_scissors.end());
    const gpu::IndexedAttachment target{.width=64,.height=32};
    auto resolve = [&](const auto& cx) { return indexed_pass_raster(pass,target,cx); };
    const auto draw = resolve(inherited);
    check(draw.clockwise && draw.cull_back && draw.raster.width == 64 && draw.raster.height == 32 &&
          draw.raster.scissor_width == 48 && draw.raster.scissor_height == 32);
    pass.cx[0x205] = 0x240;
    pass.cx[0x95] = 0x200010;
    const auto local = resolve(inherited);
    check(!local.clockwise && !local.cull_back && local.raster.scissor_width == 16);
    pass.cx.erase(0x205);
    pass.cx.erase(0x95);

    const auto carried = queue.pending(second);
    auto third = submission(3,{0xc0033500,3,0,3,0,0xc0039f00,0x20000,0,0x80000000,1});
    table(third,0x20000,{0x30e,0});
    check(carried.inherited(third) == inherited);
    const auto pending = carried.pending(third);
    // A trailing restore affects only the successor. An unsupported
    // inherited sample mask must survive until overwritten or reset.
    check(resolve(carried.inherited(third)).clockwise);
    auto fourth = submission(4,{0xc0016900,0x81,0x80000001});
    reject("unsupported_indexed_raster",[&] { resolve(pending.inherited(fourth)); });
    pass.cx[0x30e] = UINT32_MAX;
    check(resolve(pending.inherited(fourth)).clockwise);
    const auto clipped = pending.pending(fourth);
    auto fifth = submission(5,{0xc0004600,0x407});
    reject("unsupported_indexed_raster",[&] { resolve(clipped.inherited(fifth)); });
    const auto resumed = IndexedRasterQueue::after_suspend(4);
    check(resumed.inherited(fifth) == fresh.inherited(setup));
    reject("invalid_indexed_raster_suspend",[] { IndexedRasterQueue::after_suspend(0); });

    constexpr auto unverified = "unverified_indexed_raster_queue";
    const IndexedRasterQueue unknown;
    reject(unverified,[&] { unknown.inherited(setup); });
    reject(unverified,[&] { queue.inherited(setup); });
    reject(unverified,[&] { fresh.inherited(second); });
    reject(unverified,[&] { pending.inherited(third); });
    auto wrong = second;
    wrong.queue_id = 2;
    reject(unverified,[&] { (void)queue.pending(wrong); });
    wrong = second;
    wrong.origin = gpu::Origin::generated;
    reject(unverified,[&] { (void)queue.pending(wrong); });
    wrong = second;
    wrong.sequence = 0;
    reject(unverified,[&] { (void)queue.pending(wrong); });

    constexpr auto unsupported = "unsupported_indexed_raster_history";
    auto invalid = [&](std::vector<uint32_t> words, std::string_view reason) {
        auto bad = submission(2,std::move(words));
        table(bad,0x20000,{0x205,0x240,0x400,1});
        reject(reason,[&] { (void)queue.pending(bad); });
        check(queue.inherited(second).at(0x205) == 0x246);
    };
    invalid({0xc0039f00,0x20000,0,0x80000000,2},unsupported);
    invalid({0xc0039f00,0x20000,0,0x80000000,3},"missing_range");
    invalid({0xc0039f00,0x20000,0,0,1},"unsupported_table");
    invalid({0xc0039f00,0x20000,0,0x80000000,0},"unsupported_table");
    // Empty SH is an indexed barrier restore only. A register payload
    // resembling the four events cannot turn it into an allowed table.
    invalid({0xc0036300,0,0,0x80000000,0},unsupported);
    invalid({0xc0087600,0x8c,0xc0004600,0x407,0xc0004600,0x410,
             0xc0004600,0x2e,0xc0004600,0x2c,0xc0036300,0,0,0x80000000,0},unsupported);
    const std::array<uint32_t,5> empty_sh{0xc0036300,0,0,0x80000000,0};
    reject("unsupported_table",[&] { (void)gpu::inspect({empty_sh,{}}); });
    invalid({0xc0026900,0x3ff,0,1},unsupported);
    invalid({0xc0016900,0x205,0x240,0xc0039f00},"truncated_packet");
    invalid({0xc0055000,0x40000000,0,0,0x20000,0,4},unsupported);
    invalid({0xc0001200,0},unsupported);
    invalid({0xc0023f00,0,0,0},unsupported);
    invalid({0xc0016901,0x205,0x246},unsupported);
    // No speculative inheritance through a missing or taken child.
    auto jump = submission(2,{0xc0022000,0x31100,0x20000,0,0xc0023f01,0x30000,0,0x0f200003,
                              0xc0022000,0x1100,0,0});
    reject("missing_range",[&] { (void)queue.pending(jump); });
    table(jump,0x20000,{0,1});
    table(jump,0x30000,{0xc0016900,0x205,0});
    reject(unsupported,[&] { (void)queue.pending(jump); });
    jump.resources.front().bytes.assign(8,0);
    const auto skipped = queue.pending(jump);
    check(skipped.inherited(third) == inherited);

    // Adjacent snapshots cannot jointly prove a single CX table.
    auto split = submission(2,{0xc0039f00,0x20000,0,0x80000000,2});
    table(split,0x20000,{0x205,0x240});
    table(split,0x20008,{0x30f,0});
    reject("missing_range",[&] { (void)queue.pending(split); });
    split.resources.back().address -= 4;
    reject("overlapping_submission_buffers",[&] { (void)queue.pending(split); });
    auto broken = second;
    broken.commands.words.pop_back();
    try {
        (void)queue.pending(broken);
        check(false);
    } catch (const gpu::Error& error) {
        check(error.offset == 5 && std::string_view(error.reason) == "truncated_packet");
    }
    return 0;
} catch (const gpu::Error& error) {
    std::cerr << error.reason << " at " << error.offset << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
