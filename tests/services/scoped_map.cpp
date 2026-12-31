#include "cpu/prt_detach.hpp"
#include "services/scoped_map.hpp"
#include "services/heap.hpp"
#include "services/scoped_query.hpp"
#include "services/scoped_system_extra.hpp"
#include "services/batch1.hpp"
#include "services/batch4.hpp"
#include "scoped_video.hpp"
#include "scoped_write_set.hpp"

using namespace ps5;

namespace {
// Model a serialized count, one mapping and a byte total without backing pages.
struct MapImage {
    uint64_t count, size, total;
    unsigned words{};
    uint32_t type_override = UINT32_MAX;
    bool loading() const { return true; }
    void operator()(uint64_t& value) { value = words++ ? total : count; }
    void operator()(auto& record) { record = {0x100000000ull, 0, size, 2, 0x10, type_override}; }
};

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("scoped_map_test_failed at " + std::to_string(line));
}

void sparse_memory(cpu::Engine& engine) {
    using namespace services;
    constexpr auto page = ScopedDirect::page;
    constexpr uint64_t slot = 0x100000, buffer = slot + 128, commands = slot + 512;
    engine.map(slot, page, 6);
    auto& memory = engine.memory();
    ScopedMap maps;
    ScopedDirect direct;
    ScopedVm vm;
    ScopedEqueue queues;
    ScopedAudio audio;
    runtime::live_profile::ScopedVideo video;
    Counter clock;
    Batch4 batch;
    auto call = [&](Batch4::Service op, cpu::Registers r) {
        return batch.dispatch(Batch4::imports[op].nid, memory, r, video, engine, maps,
                              clock, audio, queues, direct, vm);
    };
    check(!call(Batch4::GiveMemory, {.rsi=ScopedDirect::capacity, .rdx=14*page, .r8=1, .r9=slot}));
    const auto base = batch.amm_base, backed = base + 2*page;
    // Use the recorders to generate an 88-byte MapPrt, AllocatePrt, WriteCounter submission.
    check(Batch4::write(memory, buffer, ampr_detail::Buffer{1, 5, 0, 0, 512, commands}));
    check(!call(Batch4::MapPrt, {.rdi=buffer, .rsi=base, .rdx=18*page}));
    check(!call(Batch4::AllocatePrt, {.rdi=buffer, .rsi=backed, .rdx=14*page, .rcx=12, .r8=0xf2}));
    check(!call(Batch4::WriteCounter, {.rdi=buffer, .rdx=1, .rcx=1}));
    auto submit = [&] { return call(Batch4::Submit, {.rdi=commands, .rsi=88}); };
    auto untouched = [&] {
        check(!maps.mapped_bytes() && !batch.counters[0] && !engine.gpu_readable(base, 1) &&
              !engine.gpu_readable(backed, 1) && direct.amm_bytes() == 14*page);
    };
    check(Batch4::write(memory, commands + 40, 15*page));
    check(submit() == 0x8002000c);
    untouched();
    check(Batch4::write(memory, commands + 40, 14*page));
    check(Batch4::write(memory, commands + 56, uint64_t{1020}));
    check(submit() == Batch4::invalid);
    untouched();
    check(Batch4::write(memory, commands + 56, uint64_t{1019}));
    check(Batch4::write(memory, commands + 72, uint64_t{256}));
    check(submit() == Batch4::invalid);
    untouched();
    check(Batch4::write(memory, commands + 72, uint64_t{1} << 32));
    check(!submit() && maps.mapped_bytes() == 14*page && batch.counters[0] == 1);
    check(submit() == Batch4::busy && maps.mapped_bytes() == 14*page);
    check(!maps.unchanged_protection(direct, backed, page, 0xf2));
    check(engine.gpu_readable(base, 18*page) && !engine.gpu_writable(base, 1) &&
          engine.gpu_writable(backed, 14*page) && !engine.gpu_writable(backed - 1, 2));
    std::array<uint8_t, 2> bytes{42, 23};
    check(memory.read(base, bytes) == cpu::CopyResult::unmapped &&
          memory.write(base, bytes) == cpu::CopyResult::unmapped);
    bytes = {42, 23};
    check(memory.write(backed, bytes) == cpu::CopyResult::ok);
    engine.read(backed - 1, bytes);
    check(bytes[0] == 0 && bytes[1] == 42);
    auto query = [&](uint64_t start, uint64_t stop, uint64_t permissions, uint64_t flags, uint64_t offset = 0) {
        using Info = std::array<uint64_t, 9>;
        Info info{};
        check(!scoped_virtual_query(memory, {.rdi=stop-1, .rdx=slot, .rcx=sizeof(info)}, vm, maps, direct));
        check(Batch4::read(memory, slot, info) && info == Info{start, stop, offset, permissions, flags});
    };
    query(base, backed, 0x10, 1);
    query(backed, backed + 14*page, (12ull << 32) | 0xf3, 0x12);
    query(backed + 14*page, base + 18*page, 0x10, 1);

    // A bad replacement cannot discard the active sparse table.
    auto reject = [&](auto ranges) {
        bool rejected = false;
        try { engine.set_prt_ranges(ranges); }
        catch (const std::invalid_argument& e) { rejected = std::string_view(e.what()) == "invalid_prt_range"; }
        check(rejected && engine.gpu_readable(base, 18*page) && engine.gpu_writable(backed, page));
    };
    reject(std::array{cpu::PrtRange{base + 1, page}});
    reject(std::array{cpu::PrtRange{backed, page}});
    reject(std::array{cpu::PrtRange{base, 14*page}, cpu::PrtRange{base + page, page}});
    // Release the middle 192 KiB with an immediately following counter publication.
    const auto first = backed + page, last = first + 12*page;
    const auto restart = [&] {
        check(Batch4::write(memory, buffer, ampr_detail::Buffer{1, 5, 0, 0, 512, commands}));
    };
    const auto unmap = [&](uint64_t at, uint64_t length) {
        restart();
        check(!call(Batch4::UnmapPrt, {.rdi=buffer, .rsi=at, .rdx=length}));
        check(!call(Batch4::WriteCounter, {.rdi=buffer, .rsi=18, .rdx=1, .rcx=1}));
    };
    auto release = [&] { return call(Batch4::Submit, {.rdi=commands, .rsi=48, .r8=1}); };
    for (const auto at : {first-1, first, last-1, last})
        check(Batch4::write(memory, at, uint8_t{0xa5}));
    auto unchanged = [&] {
        check(!batch.counters[18] && maps.mapped_bytes() == 14*page && engine.gpu_writable(backed, 14*page));
        for (const auto at : {first-1, first, last-1, last}) {
            uint8_t value{};
            check(Batch4::read(memory, at, value) && value == 0xa5);
        }
    };
    unmap(base+18*page, page);
    check(release() == Batch4::busy);
    unchanged();
    unmap(first, last-first);
    check(Batch4::write(memory, commands + 8, first+1));
    check(release() == Batch4::invalid);
    unchanged();
    unmap(first, last-first);
    check(Batch4::write(memory, commands + 32, uint64_t{256}));
    check(release() == Batch4::invalid);
    unchanged();
    unmap(first, last-first);
    check(!call(Batch4::WriteAddress, {.rdi=buffer, .rsi=first, .rdx=7}));
    check(call(Batch4::Submit, {.rdi=commands, .rsi=80}) == Batch4::invalid);
    unchanged();

    // Force backend rejection after releasing pages. The replacement sparse
    // table conflicts with a CPU mapping outside the AMM-owned sparse view.
    const auto conflict = base + 20*page;
    engine.map(conflict,page,6);
    unmap(first, last-first);
    check(!call(Batch4::MapPrt, {.rdi=buffer, .rsi=conflict, .rdx=page}));
    bool failed = false;
    try { call(Batch4::Submit, {.rdi=commands, .rsi=72}); }
    catch (const std::invalid_argument& e) { failed = std::string_view(e.what()) == "invalid_prt_range"; }
    check(failed);
    unchanged();
    engine.unmap_data(conflict,page);
    unmap(first, last-first);
    check(!release() && batch.counters[18] == 1 && maps.mapped_bytes() == 2*page);
    check(engine.gpu_readable(base,18*page) && !engine.gpu_writable(first,1) &&
          engine.gpu_writable(backed,page) && engine.gpu_writable(last,page));
    check(memory.read(first,bytes) == cpu::CopyResult::unmapped &&
          memory.write(last-1,{bytes.data(),1}) == cpu::CopyResult::unmapped);
    engine.read(first-1,bytes);
    check(bytes[0] == 0xa5 && bytes[1] == 0);
    engine.read(last-1,bytes);
    check(bytes[0] == 0 && bytes[1] == 0xa5);
    const auto permissions = (12ull << 32) | 0xf3;
    query(backed, first, permissions, 0x12);
    query(first, last, 0x10, 1);
    query(last, last+page, permissions, 0x12, 13*page);

    // All physical pages were occupied before release. This must reuse that hole.
    restart();
    check(!call(Batch4::AllocatePrt, {.rdi=buffer, .rsi=first, .rdx=last-first, .rcx=12, .r8=0xf2}));
    check(!call(Batch4::Submit, {.rdi=commands, .rsi=40}));
    check(maps.mapped_bytes() == 14*page && direct.amm_bytes() == 14*page &&
          engine.gpu_writable(backed,14*page));
    query(first, last, permissions, 0x12, page);
    check(memory.read(first,bytes) == cpu::CopyResult::ok && !bytes[0] && !bytes[1]);
    // An unmap may span existing zero views and several separate physical runs.
    unmap(base,18*page);
    check(!release() && !maps.mapped_bytes() && direct.amm_bytes() == 14*page);
    check(!release() && engine.gpu_readable(base,18*page) && !engine.gpu_writable(backed,1));
    query(base,base+18*page,0x10,1);
    const auto thread = engine.create({.rip=base});
    auto result = engine.run(thread, 4, std::chrono::steady_clock::now() + std::chrono::seconds(2));
    check(result.reason == cpu::Reason::fault && result.detail == "execute_unmapped");
}

// Install metadata only for budget tests. No half-gigabyte guest allocation.
struct PlanEngine final : cpu::Engine {
    void map(uint64_t, uint64_t, unsigned) override {}
    void protect_data(uint64_t, uint64_t, unsigned) override {}
    size_t expected_ranges{};
    void set_prt_ranges(std::span<const cpu::PrtRange> ranges) override { check(ranges.size() == expected_ranges); }
    cpu::GuestMemory& memory() override { throw std::runtime_error("unexpected_memory"); }
    void write(uint64_t, std::span<const uint8_t>) override { check(false); }
    void read(uint64_t, std::span<uint8_t>) override { check(false); }
    unsigned create(cpu::Registers) override { throw std::runtime_error("unexpected_create"); }
    void set_r11(unsigned, uint64_t) override { check(false); }
    cpu::Exit run(unsigned, uint64_t, std::chrono::steady_clock::time_point, uint64_t) override {
        throw std::runtime_error("unexpected_run");
    }
    bool began_execution() const override { return false; }
    void cancel() override { check(false); }
};

void sparse_record_limit() {
    using namespace services;
    constexpr uint64_t page = ScopedDirect::page, base = ScopedVm::base, count = 65536;
    constexpr auto window = 2*count*page;
    // Generate the full sparse table in one pass, without committing any pages.
    struct Ranges {
        uint64_t next = base;
        bool loading() const { return true; }
        void operator()(uint64_t& n) { n = count; }
        void operator()(uint64_t& address, uint64_t& size) {
            address = next;
            size = page;
            next += 2*page;
        }
    } archive;
    ScopedMap maps;
    ScopedDirect direct;
    PlanEngine planner;
    planner.expected_ranges = count;
    ScopedPrt::checkpoint(archive, planner, maps, direct, base, window);
    const auto revision = maps.generation();
    check(ScopedPrt(maps, direct).stage({25, base+page, page}, base, window) == 0x8002000c);
    check(maps.generation() == revision && maps.sparse_ranges().size() == count && !maps.mapped_bytes());
}

void whole_prt_release(cpu::Engine& engine, bool accelerated) {
    using namespace cpu;
    constexpr uint64_t page = services::ScopedDirect::page, base = 0x100000;
    constexpr auto size = 3*page, conflict = base + size + page;
    constexpr std::array old{PrtRange{base-page, page}};
    constexpr std::array next{PrtRange{base-page, page+size}};
    auto& memory = engine.memory();
    engine.set_prt_ranges(old);
    engine.map(base, size, 6);
    engine.protect_data(base, size, 6);
    std::vector<uint8_t> data(size, 0xa7), bytes(size);
    check(memory.write(base, data) == CopyResult::ok);
    check(!try_detach_prt(engine, base, size, old));
    check(!try_detach_prt(engine, base, page, std::array{PrtRange{base, page}}));
    if (!accelerated) {
        check(!try_detach_prt(engine, base, size, next));
        check(memory.read(base, bytes) == CopyResult::ok && bytes == data);
        return;
    }

    bool retired = false;
    check(engine.defer_gpu_writes(std::array{GpuWriteRange{base, 8}}, [&] { retired = true; }));
    const bool deferred = !try_detach_prt(engine, base, size, next) && !retired;
    engine.finish_gpu_writes();
    check(deferred && retired);
    // A later conflicting range must not publish an earlier valid replacement.
    engine.map(conflict, page, 6);
    bool failed = false;
    try {
        (void)try_detach_prt(engine, base, size, std::array{next[0], PrtRange{conflict, page}});
    } catch (const std::invalid_argument& e) {
        failed = std::string_view(e.what()) == "invalid_prt_range";
    }
    check(failed && engine.gpu_readable(base-page, page) && engine.gpu_writable(base, size));
    check(memory.read(base, bytes) == CopyResult::ok && bytes == data);

    check(try_detach_prt(engine, base, size, next));
    check(memory.read(base, bytes) == CopyResult::unmapped);
    check(engine.gpu_readable(base-page, page+size) && !engine.gpu_writable(base, 1));
    std::fill(bytes.begin(), bytes.end(), 0xff);
    engine.read(base, bytes);
    check(bytes == std::vector<uint8_t>(size));
    engine.set_prt_ranges(old);
    engine.map(base, size, 6);
    engine.protect_data(base, size, 6);
    check(memory.read(base, data) == CopyResult::ok && data == bytes);
}

void sparse_release_limits(cpu::Engine& engine, services::ScopedMap maps, uint64_t undo_mib, bool whole = false) {
    using namespace services;
    constexpr uint64_t page = ScopedDirect::page, mib = 1ull << 20;
    constexpr uint64_t slot = 0x100000, buffer = slot + 128, commands = slot + 512;
    constexpr auto total = 512*mib + page, chunk = mib/4, size = 3*chunk-page;
    const auto backing = whole ? size : size + 2*page;
    const auto cap = undo_mib*mib;
    engine.map(slot, page, 6);
    auto& memory = engine.memory();
    ScopedDirect direct;
    ScopedVm vm;
    ScopedEqueue queues;
    ScopedAudio audio;
    runtime::live_profile::ScopedVideo video;
    Counter clock;
    Batch4 batch;
    auto call = [&](Batch4::Service op, cpu::Registers r) {
        return batch.dispatch(Batch4::imports[op].nid, memory, r, video, engine, maps,
                              clock, audio, queues, direct, vm);
    };
    auto restart = [&] {
        check(Batch4::write(memory, buffer, ampr_detail::Buffer{1, 5, 0, 0, 512, commands}));
    };
    check(!call(Batch4::GiveMemory, {.rsi=ScopedDirect::capacity, .rdx=total, .r8=1, .r9=slot}));
    const auto base = batch.amm_base;
    PlanEngine planner;
    auto logical = maps;
    ScopedPrt setup(logical, direct);
    check(!setup.stage({25, base, total}, base, total));
    check(!setup.stage({26, base, total, 12 | (0xf2ull << 32), 1019}, base, total));
    setup.commit(planner, logical);
    constexpr uint32_t exhausted = 0x8002000c;
    auto plan = [&](uint64_t n) {
        return ScopedPrt(logical, direct).stage({28, base, n}, base, total);
    };
    const auto revision = logical.generation();
    check(plan(400*mib) == (cap >= 400*mib ? 0 : exhausted));
    check(!plan(cap) && plan(cap + page) == exhausted);
    // Charge all cuts in a submission before any zero snapshot can be elided.
    ScopedPrt cumulative(logical, direct);
    check(!cumulative.stage({28, base, cap/2}, base, total));
    check(!cumulative.stage({28, base+cap/2, cap/2}, base, total));
    check(cumulative.stage({28, base+cap, page}, base, total) == exhausted);
    check(logical.generation() == revision && logical.mapped_bytes() == total);
    check(logical.sparse_ranges().empty() && logical.query_mappings().size() == 1);
    check(logical.query_mappings().front().address == base && logical.query_mappings().front().size == total);

    // Exercise actual rollback on data, zero and short data chunks.
    restart();
    check(!call(Batch4::MapPrt, {.rdi=buffer, .rsi=base, .rdx=backing}));
    check(!call(Batch4::AllocatePrt, {.rdi=buffer, .rsi=base, .rdx=backing, .rcx=12, .r8=0xf2}));
    check(!call(Batch4::Submit, {.rdi=commands, .rsi=64}));
    const auto first = whole ? base : base + page, conflict = base + backing + page;
    std::vector<uint8_t> data(size, 0);
    std::fill_n(data.begin(), chunk, 0x35);
    std::fill(data.begin()+2*chunk, data.end(), 0x92);
    check(memory.write(first, data) == cpu::CopyResult::ok);
    restart();
    check(!call(Batch4::UnmapPrt, {.rdi=buffer, .rsi=first, .rdx=size}));
    check(!call(Batch4::WriteCounter, {.rdi=buffer, .rsi=4, .rdx=1, .rcx=31}));
    engine.map(conflict, page, 6);
    check(!call(Batch4::MapPrt, {.rdi=buffer, .rsi=conflict, .rdx=page}));
    bool failed = false;
    const auto before = maps.generation();
    try { call(Batch4::Submit, {.rdi=commands, .rsi=72}); }
    catch (const std::invalid_argument& e) { failed = std::string_view(e.what()) == "invalid_prt_range"; }
    check(failed && !batch.counters[4] && maps.mapped_bytes() == backing);
    check(maps.generation() == before && maps.sparse_ranges().empty());
    std::vector<uint8_t> restored(size);
    check(memory.read(first, restored) == cpu::CopyResult::ok && restored == data);
    check(engine.gpu_writable(base, backing));
    engine.unmap_data(conflict, page);
    check(!call(Batch4::Submit, {.rdi=commands, .rsi=48, .r8=1}));
    check(batch.counters[4] == 31 && maps.mapped_bytes() == backing-size);
    check(!engine.gpu_writable(first, 1) && engine.gpu_readable(first, size));
    check(memory.read(first, restored) == cpu::CopyResult::unmapped);
}

void gpu_only(cpu::Engine& engine) {
    using namespace services;
    constexpr auto page = ScopedDirect::page, size = 4*page, base = ScopedVm::base;
    constexpr uint64_t slot = 0x100000, stack = slot+128;
    constexpr uint32_t invalid = 0x80020016, exhausted = 0x8002000c, fault = 0x8002000e;
    engine.map(slot, page, 6);
    engine.map(slot+page, page, 4);
    auto& memory = engine.memory();
    ScopedVm vm;
    ScopedMap mappings;
    ScopedDirect direct;
    ScopedSystemExtra extra;
    auto put = [&](uint64_t at, uint64_t word) {
        engine.write(at, std::bit_cast<std::array<uint8_t,8>>(word));
    };
    put(slot,base);
    check(!vm.reserve(memory,slot,2*size,0x10,size));
    check(!direct.dispatch(scoped_direct_nids[1],memory,{.rdi=2*size,.rdx=3,.rcx=slot}));
    auto map = [&](const cpu::Registers& r) {
        return mappings.map(engine,r,[&](auto a,auto n) { return vm.contains(a,n); },
                                    [&](auto a,auto n) { return direct.contains(a,n); });
    };
    // MapDirectMemory2 takes alignment from the guest stack. The physical
    // allocation supplies the memory type even when this call names another.
    auto map2 = [&](uint64_t target, uint64_t physical, uint64_t alignment, bool readonly=false) {
        const uint64_t output = readonly ? slot+page : slot;
        put(output,target);
        put(stack+8,alignment);
        cpu::Registers args{.rsp=stack,.rdi=output,.rsi=size,.rdx=12,.rcx=0x30,.r8=0x10,.r9=physical};
        auto unused = [](auto...) -> uint32_t { throw std::runtime_error("unexpected_map_callback"); };
        const auto status = extra.dispatch(system_extra_nids[7],memory,args,unused,unused,map);
        uint64_t result{};
        check(scoped_io::get(memory,output,result) && result==target);
        return status;
    };
    check(map2(base,size,3*page)==invalid && map2(base+page,size,size)==invalid);
    check(map2(base,size+1,size)==invalid && map2(base,2*size,size)==exhausted);
    check(map2(base+2*size,size,size)==exhausted && map2(base,size,size,true)==fault);
    check(!mappings.mapped_bytes() && direct.contains(0,2*size) && !engine.gpu_readable(base,size));
    check(!map2(base,size,size));
    check(map2(base,0,size)==exhausted && map2(base+size,size,size)==exhausted);
    check(mappings.mapped_bytes()==size && !mappings.overlaps_physical(0,size) &&
          !mappings.overlaps_virtual(base+size,size) && !engine.gpu_writable(base+size-1,2));
    using Info = std::array<uint64_t,9>;
    Info info{};
    check(!scoped_virtual_query(memory,{.rdi=base+size-1,.rdx=slot,.rcx=sizeof(info)},vm,mappings,direct));
    check(scoped_io::get(memory,slot,info) && info==Info{base,base+size,size,(3ull<<32)|0x30,0x12});
    // Naming part of the mapping also rebases the physical query offset.
    check(!vm.name_range(base+page, page, {'x'}));
    check(!scoped_virtual_query(memory,{.rdi=base+page+1,.rdx=slot,.rcx=sizeof(info)},vm,mappings,direct));
    check(scoped_io::get(memory,slot,info) &&
          info==Info{base+page,base+2*page,size+page,(3ull<<32)|0x30,0x7812});
    check(!scoped_virtual_query(memory,{.rdi=base+size-1,.rdx=slot,.rcx=sizeof(info)},vm,mappings,direct));
    check(scoped_io::get(memory,slot,info) && info==Info{base+2*page,base+size,size+2*page,(3ull<<32)|0x30,0x12});
    put(slot,base+size);
    check(!map({.rdi=slot,.rsi=size,.rdx=0x30,.rcx=0x400010}));
    for (auto at : {base,base+size}) {
        check(mappings.owns_virtual(at,size) && engine.gpu_readable(at,size) && engine.gpu_writable(at,size));
        std::array<uint8_t,1> byte{0};
        engine.write(at,std::array<uint8_t,1>{0xa5});
        check(memory.read(at,byte)==cpu::CopyResult::protected_access && !byte[0]);
        check(memory.write(at,byte)==cpu::CopyResult::protected_access);
        check(memory.fill(at,0,size)==cpu::CopyResult::protected_access);
        engine.read(at,byte);
        check(byte[0]==0xa5);
    }
    check(!mappings.release_direct(engine,direct,size,size));
    check(!engine.gpu_readable(base,1) && !engine.gpu_writable(base,1) && !direct.contains(size,size) &&
          vm.contains(base,2*size) && mappings.mapped_bytes()==size && engine.gpu_writable(base+size,size));
    auto thread = engine.create({.rip=base+size});
    auto result = engine.run(thread,4,std::chrono::steady_clock::now()+std::chrono::seconds(2));
    check(result.reason==cpu::Reason::fault && result.detail=="execute_protected");
}

void named_views(cpu::Engine& engine) {
    using namespace services;
    constexpr uint64_t slot = 0x100000, page = ScopedDirect::page, base = DirectMemory::base;
    DirectMemory owner;
    auto& memory = engine.memory();
    engine.map(slot, page, 6);
    for (unsigned i = 0; i < 3; ++i) {
        const auto at = base + i*page;
        const bool cpu_only = i == 2;
        const auto prior = owner.generation();
        check(!owner.allocate(memory, page, page, 12, slot));
        check(!owner.owns_virtual(at, 1) && owner.generation() == prior);
        engine.write(slot + 8, std::array<uint8_t,8>{});
        check(!owner.map_named(memory, slot+8, page, cpu_only ? 2 : 0x32, 0, i*page, page, slot+16,
            [&](uint64_t address, DirectView view) {
                check(address == at);
                view.install(engine);
            }, cpu_only));
        check(owner.generation() != prior && owner.owns_virtual(at, page));
        check(owner.cpu_contains(at, page) == cpu_only && !owner.device_only(at, page));
        check(owner.gpu_readable(engine, at, page) == !cpu_only);
        check(owner.gpu_writable(engine, at, page) == !cpu_only);
        std::array<uint8_t,1> byte{42};
        check(memory.read(at, byte) == cpu::CopyResult::ok && !byte[0]);
    }
    check(engine.gpu_readable(base, 2*page) && !owner.gpu_readable(engine, base, 2*page));
    engine.protect_data(base, page, 4);
    check(!owner.gpu_writable(engine, base, page));
    engine.protect_data(base+2*page, page, 6);
    check(!owner.gpu_readable(engine, base+2*page, page));
}

void nonfixed_view(cpu::Engine& engine) {
    using namespace services;
    constexpr uint64_t slot = 0x100000, size = 4 * ScopedVm::page;
    ReservedMemory session(true, false);
    Batch4 amm;
    auto& memory = engine.memory();
    engine.map(slot, ScopedVm::page, 6);
    check(!session.direct.dispatch(scoped_direct_nids[1], memory, {.rdi=size, .rsi=size, .rdx=3, .rcx=slot}));
    uint64_t offset{};
    check(scoped_io::get(memory, slot, offset));
    auto place = [&] {
        const cpu::Registers args{.rdi=slot, .rsi=size, .rdx=0xf3, .rcx=0x400000, .r8=offset, .r9=size};
        return session.vm.map_anywhere(memory, args, [&](const auto& fixed) {
            return session.map(engine, fixed, amm);
        });
    };
    check(scoped_io::put(memory, slot, uint64_t{}) && !place());
    uint64_t address{};
    check(scoped_io::get(memory, slot, address) && address == ScopedVm::base);
    check(session.mappings.gpu_readable(engine, address, size) && session.mappings.gpu_writable(engine, address, size));
    const auto views = session.mappings.query_mappings();
    check(views.size() == 1 && views.front().flags == 0x400010);
    check(place() == 0x8002000cu); // A second view cannot alias this physical allocation.
    uint64_t after{};
    check(scoped_io::get(memory, slot, after) && after == address);
    check(!session.vm.contains(address + size, size) && session.mappings.mapped_bytes() == size);
}

void gpu_runs(cpu::Engine& engine) {
    using namespace services;
    using runtime::live_profile::ScopedWriteSet;
    constexpr uint64_t slot = 0x100000, base = ScopedVm::base;
    constexpr uint64_t page = ScopedDirect::page, tile = 4*page, count = 512;
    constexpr uint64_t span = count*tile, first = base+tile, middle = span/2;
    constexpr uint32_t exhausted = 0x8002000c, busy = 0x80020010;
    ReservedMemory session(true, false);
    auto& [vm, direct, maps] = session;
    Batch4 amm;
    auto& memory = engine.memory();
    engine.map(slot,page,6);
    auto put = [&](uint64_t at) { engine.write(slot,std::bit_cast<std::array<uint8_t,8>>(at)); };
    put(base);
    check(!vm.reserve(memory,slot,2*span+tile,0x10,tile));
    auto allocate = [&](uint64_t n) {
        check(!direct.dispatch(scoped_direct_nids[1],memory,{.rdi=n,.rdx=3,.rcx=slot}));
        uint64_t result{};
        check(scoped_io::get(memory,slot,result));
        return result;
    };
    check(!allocate(2*span+tile));
    auto map = [&](uint64_t address, uint64_t physical, uint64_t size=4*ScopedDirect::page, uint32_t prot=0x30) {
        put(address);
        return session.map(engine,{.rdi=slot,.rsi=size,.rdx=prot,.rcx=0x10,.r8=physical},amm);
    };
    check(!maps.owns_virtual(base, tile));
    check(!map(base,2*span,tile,0x32));
    check(session.unreserve(base,2*span+tile,amm)==busy);
    check(maps.gpu_readable(engine,base,tile) && maps.gpu_writable(engine,base,tile));
    for (uint64_t i = 0; i < span; i += tile) check(!map(first+i,i));
    check(engine.gpu_readable(first,span) && engine.gpu_writable(first,span));
    check(maps.device_only(first,tile) && !maps.gpu_readable(engine,first,span));
    check(maps.covers_virtual(first,span) && !maps.owns_virtual(first,span));
    check(map(first+middle,span)==exhausted && map(first+span,middle)==exhausted);
    // Insert virtual runs in reverse, leaving holes in both address spaces.
    for (uint64_t i = 0; i < span; i += 2*tile)
        check(!map(first+2*span-tile-i,span+i));
    const auto total = tile+span+span/2;
    check(maps.mapped_bytes()==total && !maps.covers_virtual(first+span,span));
    check(map(first+span+page,2*span-tile)==exhausted);
    check(map(first+span,span+tile+page)==exhausted);
    check(maps.mapped_bytes()==total && !maps.overlaps_virtual(first+span,tile) &&
          !maps.overlaps_physical(2*span-tile,tile) && !engine.gpu_readable(first+span-1,2));
    constexpr auto target = first+middle, other = first+2*span-tile;
    constexpr std::array<uint8_t,4> color{0x21,0x32,0x43,0x54};
    std::array<uint8_t,4> bytes{};
    for (auto at : {first,target,other}) {
        check(engine.gpu_writable(at,tile) && !maps.cpu_contains(at,1));
        check(memory.write(at,color)==cpu::CopyResult::protected_access);
        check(memory.read(at,bytes)==cpu::CopyResult::protected_access);
        check(memory.fill(at,0,tile)==cpu::CopyResult::protected_access);
    }
    // Privileged transfers can cross shared/device and device/device
    // boundaries. A rejected CPU write must leave both halves intact.
    for (auto boundary : {first,first+tile}) {
        engine.write(boundary-2,color);
        check(memory.write(boundary-2,std::array<uint8_t,4>{})==cpu::CopyResult::protected_access);
        engine.read(boundary-2,bytes);
        check(bytes==color);
    }
    // Individual device views are valid draw targets. Adjacency alone
    // cannot grant ownership across two mappings or across a gap.
    gpu::SubmissionCapture capture{gpu::Origin::live,1,1,0x400000,{base,{0}}};
    auto rejects = [](auto&& action, std::string_view reason) {
        try { action(); }
        catch (const std::runtime_error& e) { check(e.what()==reason); return; }
        throw std::runtime_error("accepted_invalid_gpu_run");
    };
    ScopedWriteSet writes(engine,maps,capture,base+128);
    for (auto at : {target,other})
        rejects([&]{ writes.protect_draw_input(at-1,2); },"invalid_scoped_draw_input");
    writes.protect_draw_input(first,tile);
    writes.stage(target,color);
    writes.read_ordered_image(target,bytes);
    check(bytes==color);
    engine.read(target,bytes);
    check(bytes!=color);
    rejects([&]{ writes.read_ordered_image(target+1,bytes); },"partial_scoped_image_dependency");
    rejects([&]{ writes.read_ordered_image(target-1,bytes); },"invalid_scoped_image_input");
    writes.stage(other,color);
    writes.commit();
    check(maps.release_direct(engine,direct,middle-page,2*page)==busy);
    check(maps.mapped_bytes()==total && direct.contains(middle-page,2*page));
    engine.read(target,bytes);
    check(bytes==color);
    ScopedWriteSet stale(engine,maps,capture,base+128);
    stale.stage(other,std::array<uint8_t,4>{});
    stale.stage(target,std::array<uint8_t,4>{});
    // Both the original and replacement views contain zeros at this offset.
    ScopedWriteSet recycled(engine,maps,capture,base+128);
    recycled.stage(other,std::array<uint8_t,4>{});
    recycled.stage(target+4,color);
    check(!maps.release_direct(engine,direct,middle,tile));
    rejects([&]{ stale.commit(); },"invalid_scoped_write_target");
    engine.read(other,bytes);
    check(bytes==color && !engine.gpu_readable(target,1) && !engine.gpu_writable(target,1));
    check(!maps.overlaps_virtual(target,tile) && !maps.overlaps_physical(middle,tile));
    check(engine.gpu_writable(target-tile,tile) && engine.gpu_writable(target+tile,tile));
    check(allocate(tile)==middle && !map(target,middle));
    engine.read(target,bytes);
    check(bytes==std::array<uint8_t,4>{} && maps.mapped_bytes()==total);
    rejects([&]{ recycled.commit(); },"stale_scoped_mapping");
    engine.read(other,bytes);
    check(bytes==color);
    engine.read(target+4,bytes);
    check(bytes==std::array<uint8_t,4>{});
    check(map(target,2*span-tile)==exhausted && map(first+span,middle)==exhausted);

    // Cutting a device-only mapping must preserve the right fragment's
    // offset into its original storage, even after the hole is reused.
    engine.write(target+3*page,color);
    check(!maps.release_direct(engine,direct,middle+2*page,page));
    check(!engine.gpu_readable(target+2*page,1));
    check(allocate(page)==middle+2*page && !map(target+2*page,middle+2*page,page));
    engine.read(target+3*page,bytes);
    check(bytes==color);

    // Make just one interior page CPU-visible. Preserve device contents
    // without widening CPU access on either side of the split.
    const auto inner = target+page;
    engine.write(inner,color);
    check(!maps.mtypeprotect(engine,direct,inner,page,11,0x12));
    check(memory.read(inner,bytes)==cpu::CopyResult::ok && bytes==color);
    check(!engine.gpu_writable(inner,page) && engine.gpu_readable(target,tile));
    for (auto at : {target,inner+page}) {
        check(memory.read(at,bytes)==cpu::CopyResult::protected_access);
        check(engine.gpu_writable(at,page));
    }
    check(!maps.release_direct(engine,direct,middle+page,page));
    check(allocate(page)==middle+page && !map(inner,middle+page,page));
    check(memory.read(inner,bytes)==cpu::CopyResult::protected_access);
    engine.read(inner,bytes);
    check(bytes==std::array<uint8_t,4>{} && engine.gpu_writable(target,tile));
}

void memory_types(cpu::Engine& engine) {
    using namespace services;
    constexpr auto page = ScopedDirect::page, base = ScopedVm::base, mid = base + page;
    constexpr uint64_t slot = 0x100000, output = slot + 64;
    constexpr uint32_t invalid = 0x80020016, denied = 0x8002000d, exhausted = 0x8002000c;
    engine.map(slot, page, 6);
    auto& memory = engine.memory();
    ScopedVm vm;
    ScopedMap mappings;
    ScopedDirect direct;
    engine.write(slot, std::bit_cast<std::array<uint8_t, 8>>(base));
    check(!vm.reserve(memory, slot, 6*page, 0x10, page));
    check(!direct.dispatch(scoped_direct_nids[1], memory, {.rdi=6*page, .rdx=3, .rcx=slot}));
    engine.write(slot, std::bit_cast<std::array<uint8_t, 8>>(base));
    check(!mappings.map(engine, {.rdi=slot, .rsi=5*page, .rdx=0x32, .rcx=0x10, .r8=page},
                         [&](auto a, auto n) { return vm.contains(a,n); },
                         [&](auto a, auto n) { return direct.contains(a,n); }));
    auto change = [&](uint64_t at, uint64_t size, uint32_t type, uint32_t prot) {
        return Batch1::mtypeprotect(engine, mappings, direct, {.rdi=at,.rsi=size,.rdx=type,.rcx=prot});
    };
    auto verify = [&](uint64_t at, uint64_t size, uint32_t type, uint32_t prot) {
        using Info = std::array<uint64_t, 9>;
        const Info expected{at, at+size, page+(at-base), (uint64_t(type)<<32)|prot, 0x12};
        check(!scoped_virtual_query(memory, {.rdi=at+size-1,.rdx=output,.rcx=sizeof(Info)},
                                    vm, mappings, direct));
        std::array<uint8_t, sizeof(Info)> bytes{};
        engine.read(output, bytes);
        check(std::bit_cast<Info>(bytes) == expected);
    };
    const auto before = mappings.generation();
    check(!change(UINT64_MAX,0,10,0));
    check(change(mid,page,10,0x12) == denied);
    check(change(mid,page,UINT32_MAX,0x12) == invalid && change(mid,page,127,0x12) == invalid);
    check(change(mid,page,11,0x16) == invalid); // executable protection is never granted
    check(change(mid,5*page,11,0x12) == exhausted); // unbacked final page
    auto empty = cpu::unicorn();
    bool failed = false;
    try { mappings.mtypeprotect(*empty, direct, mid, 3*page, 11, 0x12); }
    catch (const std::invalid_argument& e) { failed = std::string_view(e.what()) == "invalid_data_range"; }
    check(failed && engine.gpu_writable(base,5*page));
    check(mappings.generation() == before);
    verify(base,5*page,3,0x33);

    // Round both ends out to pages. The CPU can still write 0x12 memory,
    // while the GPU can only read it. The adjacent pages keep both writes.
    check(!change(mid+1,3*page-2,11,0x12));
    check(!mappings.unchanged_protection(direct, mid, 3*page, 0x12));
    verify(base,page,3,0x33);
    check(mappings.generation() != before && mappings.gpu_readable(engine,mid,page) &&
          !mappings.gpu_writable(engine,mid,page));
    verify(mid,3*page,11,0x13);
    verify(mid+3*page,page,3,0x33);
    check(mappings.mapped_bytes() == 5*page && engine.gpu_readable(base,5*page) &&
          engine.gpu_writable(base,page) && !engine.gpu_writable(mid,3*page) &&
          !engine.gpu_writable(mid-1,2) && engine.gpu_writable(mid+3*page,page));
    std::array<uint8_t,1> byte{42};
    check(memory.write(mid,byte) == cpu::CopyResult::ok);
    check(!change(mid,3*page,11,0x11));
    verify(mid,3*page,11,0x11);
    byte[0] = 0;
    check(memory.write(mid,byte) == cpu::CopyResult::protected_access &&
          memory.read(mid,byte) == cpu::CopyResult::ok && byte[0] == 42 &&
          engine.gpu_readable(mid,3*page) && !engine.gpu_writable(mid,page));
    check(!change(mid,3*page,11,0x32) && engine.gpu_writable(mid,3*page));
    check(!change(mid,3*page,11,0x13) && !engine.gpu_writable(mid,page) &&
          memory.write(mid,byte) == cpu::CopyResult::ok);
    check(!mappings.release_direct(engine,direct,3*page,page));
    check(mappings.mapped_bytes() == 4*page && !engine.gpu_readable(mid+page,page));
    check(change(mid,3*page,11,0x32) == exhausted && !engine.gpu_writable(mid,page));
    verify(mid,page,11,0x13);
    verify(mid+2*page,page,11,0x13);
}

struct UnusedArchive {
    bool loading() const { return false; }
    void operator()(auto&) { throw std::logic_error("unexpected_alias_archive_write"); }
};

void gpu_aliases(cpu::Engine& engine, bool supported, uint64_t base, uint64_t physical, uint64_t size) {
    using namespace services;
    constexpr uint64_t slot = 0x100000, page = ScopedDirect::page;
    constexpr uint32_t exhausted = 0x8002000c, busy = 0x80020010;
    ReservedMemory session(false, true, true);
    auto& [vm, direct, maps] = session;
    direct = ScopedDirect::large();
    auto& memory = engine.memory();
    engine.map(slot, page, 6);
    auto put = [&](uint64_t address) { engine.write(slot, std::bit_cast<std::array<uint8_t,8>>(address)); };
    put(base);
    check(!vm.reserve(memory, slot, 8*size, 0x10, page));
    auto allocate = [&](uint64_t n) {
        check(!direct.allocate_range(memory, {.rdi=physical, .rsi=physical+n, .rdx=n,
                                              .rcx=page, .r8=3, .r9=slot}));
    };
    auto map = [&](uint64_t address, uint64_t offset, uint64_t bytes, uint32_t protection = 0x30,
                   std::span<const ScopedMap::Pin> pins = {}) {
        put(address);
        const auto result = maps.map(engine, {.rdi=slot, .rsi=bytes, .rdx=protection, .rcx=0x10, .r8=offset},
                                     [&](auto at, auto n) { return vm.contains(at,n); },
                                     [&](auto at, auto n) { return direct.contains(at,n); }, pins);
        uint64_t output{};
        check(scoped_io::get(memory, slot, output) && output == address);
        return result;
    };
    // One allocation spans the exact run and a neighboring, CPU-accessible view.
    const auto second = base+2*size, third = base+4*size, spare = base+6*size, neighbor = base+7*size;
    allocate(2*size);
    check(!map(base, physical, size));
    check(!map(neighbor, physical+size, size, 0x32));
    check(!maps.has_gpu_aliases());
    const auto before = maps.generation();
    if (!supported) {
        check(map(second, physical, size) == exhausted);
        check(maps.generation() == before && !engine.gpu_readable(second, size));
        return;
    }

    // Physical coverage alone cannot authorize a partial or mixed-permission alias.
    check(map(second, physical, size-page) == exhausted);
    check(map(second, physical+page, size) == exhausted);
    check(map(second, physical, size, 0x32) == exhausted);
    check(map(second, physical+size, size) == exhausted);
    check(map(base+page, physical, size) == exhausted);
    const std::array pinned{ScopedMap::Pin{base+page, page}};
    check(map(second, physical, size, 0x30, pinned) != 0);
    check(maps.generation() == before && !maps.has_gpu_aliases() && maps.mapped_bytes() == 2*size);
    check(maps.query_mappings().size() == 2 && !engine.gpu_readable(second, size));

    std::array<uint8_t,4> bytes{}, value{1,2,3,4};
    engine.write(base+page-2, value);
    check(!map(second, physical, size));
    engine.read(second+page-2, bytes);
    check(bytes == value && maps.has_gpu_aliases());
    check(!map(third, physical, size));
    const auto group = maps;
    check(maps.mapped_bytes() == 2*size && maps.query_mappings().size() == 4);
    for (auto at : {base, second, third}) {
        check(maps.device_only(at, size) && maps.gpu_writable(engine, at, size));
        check(memory.write(at, value) == cpu::CopyResult::protected_access);
        check(memory.read(at, bytes) == cpu::CopyResult::protected_access);
        check(memory.fill(at, 0, size) == cpu::CopyResult::protected_access);
        ++value[0];
        engine.write(at+page-2, value);
        for (auto other : {base, second, third}) {
            engine.read(other+page-2, bytes);
            check(bytes == value);
        }
        const std::array pin{ScopedMap::Pin{at+size-1, 1}};
        check(maps.release_direct(engine, direct, physical, size, pin) == busy);
        check(maps.mtypeprotect(engine, direct, at, page, 11, 0x12) != 0);
    }
    UnusedArchive archive;
    try { session.checkpoint_automatic(archive); check(false); }
    catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "checkpoint_gpu_aliases"); }
    check(map(spare, physical+page, page) == exhausted);
    check(maps.release_direct(engine, direct, physical+page, page) == busy);
    check(maps.generation() == group.generation() && direct.contains(physical, 2*size));
    check(maps.has_gpu_aliases() && maps.mapped_bytes() == 2*size && !maps.overlaps_virtual(spare, size));

    check(!maps.release_direct(engine, direct, physical, size));
    check(!maps.has_gpu_aliases() && maps.mapped_bytes() == size && !direct.contains(physical, size));
    check(maps.same_owner(group, neighbor, size) && engine.gpu_writable(neighbor, size));
    for (auto at : {base, second, third}) {
        check(!maps.overlaps_virtual(at, size) && !engine.gpu_readable(at, 1));
        check(memory.read(at, bytes) == cpu::CopyResult::unmapped);
    }
    allocate(size);
    check(!map(second, physical, size) && !maps.same_owner(group, second, size));
    engine.read(second+page-2, bytes);
    check(bytes == std::array<uint8_t,4>{} && !maps.has_gpu_aliases());
}

// #918 standard-profile controls retain exact and partial overlap rejection.
// The generated owner and release history are independent of Automatic.
void physical_overlap(cpu::Engine& engine, uint64_t base, uint64_t physical, bool trace_only = false) {
    using namespace services;
    constexpr uint64_t slot = 0x100000, size = 4*ScopedDirect::page;
    constexpr uint32_t fixed = 0x10, exhausted = 0x8002000c, busy = 0x80020010;
    const auto target = base + 2*size;
    const uint32_t protection = trace_only ? 3 : 0x30;
    engine.map(slot, ScopedDirect::page, 6);
    auto& memory = engine.memory();
    ScopedVm vm;
    ScopedDirect direct;
    ScopedMap maps;
    engine.write(slot, std::bit_cast<std::array<uint8_t, 8>>(base));
    check(!vm.reserve(memory, slot, 3*size, fixed, size));
    auto allocate = [&](uint64_t length, uint32_t type) {
        check(!direct.allocate_range(memory, {.rdi=physical, .rsi=physical+length,
              .rdx=length, .rcx=size, .r8=type, .r9=slot}));
        uint64_t offset{};
        check(scoped_io::get(memory, slot, offset) && offset == physical);
    };
    auto map = [&](uint64_t address, uint64_t offset) {
        engine.write(slot, std::bit_cast<std::array<uint8_t, 8>>(address));
        const auto result = maps.map(engine,
            {.rdi=slot, .rsi=size, .rdx=protection, .rcx=fixed, .r8=offset},
            [&](auto at, auto n) { return vm.contains(at, n); },
            [&](auto at, auto n) { return direct.contains(at, n); });
        uint64_t output{};
        check(scoped_io::get(memory, slot, output) && output == address);
        return result;
    };
    auto view = [&](size_t index, uint64_t address, uint64_t offset) {
        const auto views = maps.query_mappings();
        check(index < views.size());
        const auto& v = views[index];
        check(v.address == address && v.physical == offset && v.size == size &&
              v.protection == protection && v.flags == fixed);
    };
    auto reject = [&](uint64_t offset, uint32_t expected) {
        const auto generation = maps.generation();
        check(map(target, offset) == expected && maps.generation() == generation);
        check(!maps.overlaps_virtual(target, size) && !engine.gpu_readable(target, size));
        std::array<uint8_t, 1> byte{};
        check(memory.read(target, byte) == cpu::CopyResult::unmapped);
    };

    // #916 adjacent control and two half-view intersections in one allocation.
    allocate(2*size, 3);
    check(!map(base, physical));
    check(!map(base + size, physical + size));
    reject(physical + size/2, exhausted);
    check(maps.mapped_bytes() == 2*size && maps.query_mappings().size() == 2);
    view(0, base, physical);
    view(1, base + size, physical + size);
    if (trace_only) {
        // Only the second half of this bounded interval remains available.
        if (AllocationTrace::enabled()) {
            const auto length = 4 * size;
            check(direct.allocate_range(memory, {.rdi=physical, .rsi=physical+length,
                .rdx=length, .rcx=size, .r9=slot}) == 0x80020023);
        }
        return; // Keep the #916 diagnostic stream to one map rejection.
    }

    reject(physical + 1, 0x80020016); // Misaligned requests fail argument validation.

    // Exact reuse conflicts both before and after a failed two-view release.
    reject(physical, exhausted);
    const auto generation = maps.generation();
    check(maps.release_direct(engine, direct, physical, 2*size) == busy);
    check(maps.generation() == generation && direct.contains(physical, 2*size));
    reject(physical, exhausted);
    view(0, base, physical);
    view(1, base + size, physical + size);
    check(engine.gpu_writable(base, size) && engine.gpu_writable(base + size, size));

    // Releasing the first view trims the allocation. An unallocated
    // request has the same result code as a live collision, but no owner.
    check(!maps.release_direct(engine, direct, physical, size));
    check(maps.generation() != generation && vm.contains(base, 3*size));
    check(!direct.contains(physical, size) && !maps.overlaps_physical(physical, size));
    check(!maps.overlaps_virtual(base, size) && !engine.gpu_readable(base, size));
    reject(physical, exhausted);
    check(maps.mapped_bytes() == size && maps.query_mappings().size() == 1);
    view(0, base + size, physical + size);

    // Reallocate the same offset with a distinct type and retry unchanged.
    allocate(size, 10);
    check(!map(target, physical));
    uint32_t type{};
    check(direct.query_type(physical, size, type) && type == 10);
    check(direct.query_type(physical + size, size, type) && type == 3);
    check(maps.mapped_bytes() == 2*size && maps.query_mappings().size() == 2);
    view(0, base + size, physical + size);
    view(1, target, physical);
    check(engine.gpu_writable(target, size) && !engine.gpu_readable(base, size));
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--allocation-trace") {
        using namespace services;
        Heap heap;
        heap.enable_secondary_arena();
        AllocationTrace trace(Heap::secondary_capacity);
        const auto address = heap.malloc(1);
        heap.free(address);
        try { heap.free(address); }
        catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "invalid_heap_free") throw;
        }
        check(heap.malloc(17) == address);
        physical_overlap(*cpu::unicorn(), 0x9000000000, 0x100000000, true);
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--physical-overlap") {
        physical_overlap(*cpu::unicorn(), 0x9000000000, 0x100000000, true);
        return 0;
    }
    for (auto [base, physical] : {std::pair{0x9000000000ull, 0x100000000ull},
                                 std::pair{0x5000000000ull, 0x200000000ull}}) {
        physical_overlap(*cpu::unicorn(), base, physical);
        if (cpu::fexcore_primary_available()) physical_overlap(*cpu::fexcore(), base, physical);
    }
    gpu_aliases(*cpu::unicorn(), false, 0x5000000000, 0x200000000, 4*services::ScopedDirect::page);
    if (cpu::fexcore_primary_available()) {
        gpu_aliases(*cpu::fexcore(), true, 0x9000000000, 0x100000000, 4*services::ScopedDirect::page);
        gpu_aliases(*cpu::fexcore(), true, 0x5000000000, 0x200000000, 3*services::ScopedDirect::page);
    }
    named_views(*cpu::unicorn());
    if (cpu::fexcore_primary_available()) named_views(*cpu::fexcore());
    nonfixed_view(*cpu::unicorn());
    if (cpu::fexcore_primary_available()) nonfixed_view(*cpu::fexcore());
    gpu_runs(*cpu::unicorn());
    if (cpu::fexcore_primary_available()) gpu_runs(*cpu::fexcore());
    gpu_only(*cpu::unicorn());
    if (cpu::fexcore_primary_available()) gpu_only(*cpu::fexcore());
    whole_prt_release(*cpu::unicorn(), false);
    if (cpu::fexcore_primary_available()) whole_prt_release(*cpu::fexcore(), true);
    sparse_record_limit();
    auto release_limits = [](services::ScopedMap maps, uint64_t undo_mib) {
        sparse_release_limits(*cpu::unicorn(), maps, undo_mib);
        if (cpu::fexcore_primary_available()) sparse_release_limits(*cpu::fexcore(), maps, undo_mib);
    };
    release_limits(services::ScopedMap::automatic(), 512);
    release_limits(services::ScopedMap{}, 256);
    release_limits(services::ScopedMap(true), 256);
    release_limits(services::ScopedMap::large(), 512);
    if (cpu::fexcore_primary_available()) sparse_release_limits(*cpu::fexcore(), services::ScopedMap::large(), 512, true);
    sparse_memory(*cpu::unicorn());
    if (cpu::fexcore_primary_available()) sparse_memory(*cpu::fexcore());
    memory_types(*cpu::unicorn());
    if (cpu::fexcore_primary_available()) memory_types(*cpu::fexcore());
    constexpr uint64_t page = 0x4000, slot = 0x100000, base = 0x9000000000;
    constexpr uint32_t fault = 0x8002000e, invalid = 0x80020016, exhausted = 0x8002000c;
    auto engine = cpu::unicorn();
    engine->map(slot, page, 6);
    engine->map(slot + page, page, 4);
    auto& memory = engine->memory();
    services::ScopedMap mapper;
    auto owns = [](uint64_t start, uint64_t size) {
        return start >= base && start - base < 4 * page && size <= 4 * page - (start - base);
    };
    auto allocated = [](uint64_t start, uint64_t size) { return start < 4 * page && size <= 4 * page - start; };
    cpu::Registers regs{.rdi = slot, .rsi = 2 * page, .rdx = 0xc2, .rcx = 0x400010};
    auto map = [&](uint64_t target, const cpu::Registers& r) {
        auto in = std::bit_cast<std::array<uint8_t, 8>>(target);
        engine->write(r.rdi, in);
        auto result = mapper.map(*engine, r, owns, allocated);
        decltype(in) out{};
        check(memory.read(r.rdi, out) == cpu::CopyResult::ok && out == in);
        return result;
    };
    auto bad = regs;
    bad.rdi = slot + page - 4;
    check(map(base, bad) == fault);
    bad.rdi = UINT64_MAX - 3;
    check(mapper.map(*engine, bad, owns, allocated) == fault);
    for (auto prot : {0, 4, 7, 0x34, 0x12, 0x36, 0x132, 0xc6, 0xff}) {
        bad = regs;
        bad.rdx = prot;
        check(map(base, bad) == invalid);
    }
    bad = regs;
    bad.rcx = 0;
    check(map(base, bad) == invalid);
    bad = regs;
    bad.r9 = 3 * page;
    check(map(base, bad) == invalid);
    bad.r9 = 2 * page;
    check(map(base + page, bad) == invalid);
    bad = regs;
    bad.r8 = 3 * page;
    check(map(base, bad) == exhausted);
    bad.r8 = 1;
    check(map(base, bad) == invalid);
    bad = regs;
    bad.rsi = page - 1;
    check(map(base, bad) == invalid);
    check(map(base + 3 * page, regs) == exhausted);
    check(map(base + 1, regs) == invalid && map(slot, regs) == fault);
    check(!mapper.overlaps_virtual(base, 4 * page) && !mapper.overlaps_physical(0, 4 * page));
    std::array<uint8_t, 1> byte{123};
    check(memory.write(base, byte) == cpu::CopyResult::unmapped);
    check(!map(base, regs));
    check(memory.write(base + 2 * page - 1, byte) == cpu::CopyResult::ok);
    check(!engine->gpu_readable(base, page) && !engine->gpu_writable(base, page));
    check(mapper.overlaps_physical(page, 2 * page) && !mapper.overlaps_physical(2 * page, 1));
    check(mapper.overlaps_virtual(base - 1, 2) && !mapper.overlaps_virtual(base, 0));
    regs.r8 = page;
    check(map(base + 2 * page, regs) == exhausted);
    regs.r8 = 2 * page;
    check(map(base + page, regs) == exhausted);
    regs.rdx = 1;
    check(!map(base + 2 * page, regs));
    check(memory.write(base + 2 * page, byte) == cpu::CopyResult::protected_access);
    check(memory.read(base + 2 * page, byte) == cpu::CopyResult::ok && !byte[0]);

    // Independent containment callbacks accept this otherwise valid request.
    // It must fail on cumulative consumption before a large host allocation.
    check(mapper.mapped_bytes() == 4 * page);
    regs.rsi = services::ScopedMap::budget - 3 * page;
    regs.r8 = 4 * page;
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(base + 4 * page));
    auto all = [](uint64_t, uint64_t) { return true; };
    check(mapper.map(*engine, regs, all, all) == exhausted);
    check(!mapper.overlaps_virtual(base + 4 * page, page) && !engine->began_execution());
    check(mapper.mapped_bytes() == 4 * page);
    // Cross the previous cap and reach the exact new limit without backing
    // either large request. The reservation callback stops before allocation.
    for (uint64_t total : {(1ull << 30) + page, 1536ull << 20}) {
        regs.rsi = total - 4 * page;
        bool verified = false;
        check(mapper.map(*engine, regs, [&](auto, auto) { verified = true; return false; }, all) == exhausted);
        check(verified && mapper.mapped_bytes() == 4 * page);
    }
    // Extended mode is local to this instance and cannot come from a checkpoint.
    constexpr uint64_t large = 3ull << 30;
    services::ScopedMap extended(true);
    MapImage image{1, services::ScopedMap::budget, services::ScopedMap::budget};
    extended.checkpoint(image);
    for (uint64_t total : {services::ScopedMap::budget + page, large, large + page}) {
        regs.rsi = total - extended.mapped_bytes();
        bool reached = false;
        check(extended.map(*engine, regs, [&](auto, auto) { reached = true; return false; }, all) == exhausted);
        check(reached == (total <= large) && extended.mapped_bytes() == services::ScopedMap::budget);
    }
    auto bad_image = [&](services::ScopedMap& target, MapImage input, std::string_view reason) {
        const auto before = target.mapped_bytes();
        try { target.checkpoint(input); }
        catch (const std::runtime_error& e) {
            check(e.what() == reason && target.mapped_bytes() == before);
            return;
        }
        throw std::runtime_error("invalid_map_checkpoint_accepted");
    };
    bad_image(mapper, {1, large, large}, "checkpoint_map_limit");
    bad_image(extended, {large / page + 1, page, large + page}, "checkpoint_map_limit");
    bad_image(extended, {1, large + page, large + page}, "checkpoint_map_limit");
    bad_image(extended, {1, large, large - page}, "checkpoint_map_accounting");
    bad_image(extended, {1, page, UINT64_MAX}, "checkpoint_map_accounting");
    bad_image(extended, {1, page, page, 0, 10}, "checkpoint_map_type");
    MapImage full{1, large, large};
    extended.checkpoint(full);
    check(extended.mapped_bytes() == large && extended.query_mappings().size() == 1);

    auto reject_fill = [&](uint64_t start, uint64_t size, std::string_view reason) {
        try { mapper.fill(memory, start, 0, size); }
        catch (const std::runtime_error& e) { check(e.what() == reason); return; }
        throw std::runtime_error("unexpected_fill");
    };
    reject_fill(base + 2 * page, page, "memset_write_denied");
    reject_fill(base + page, page + 1, "memset_write_denied");
    check(memory.read(base + 2 * page - 1, byte) == cpu::CopyResult::ok && byte[0] == 123);
    reject_fill(base, UINT64_MAX, "unowned_direct_fill");
    regs.rsi = 128 * page;
    regs.rdx = 0xc2;
    check(!mapper.map(*engine, regs, all, all));
    const auto slab = base + 4 * page;
    check(mapper.cpu_contains(slab, regs.rsi) && !mapper.cpu_contains(slab, 0));
    check(!mapper.cpu_contains(slab + 1, regs.rsi) && !mapper.cpu_contains(UINT64_MAX, 1));
    check(mapper.fill(memory, slab, 0x1ff, regs.rsi) == slab);
    check(memory.read(slab, byte) == cpu::CopyResult::ok && byte[0] == 0xff);
    const auto last = slab + regs.rsi - 1;
    reject_fill(slab + 1, regs.rsi, "unowned_direct_fill");
    check(memory.read(last, byte) == cpu::CopyResult::ok && byte[0] == 0xff);
    regs.rsi = page;
    regs.r8 = 160 * page;
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(last + page + 1));
    check(!mapper.map(*engine, regs, all, all));
    reject_fill(last, page + 2, "unowned_direct_fill");
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(last + 1));
    regs.r8 += page;
    check(!mapper.map(*engine, regs, all, all));
    check(!mapper.cpu_contains(last, 2)); // contiguous virtual ranges, distinct ownership
    check(mapper.fill(memory, slab + 1, 23, last + page + 1 - slab) == slab + 1);
    check(memory.read(last + page + 1, byte) == cpu::CopyResult::ok && byte[0] == 23);
    for (auto prot : {0x32, 0x33, 0xf2, 0xf3}) {
        const auto address = base + (192 + uint64_t(prot)) * page;
        engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(address));
        regs.rdx = prot;
        regs.r8 = address - base;
        check(!mapper.map(*engine, regs, all, all));
        check(engine->gpu_readable(address, page) && engine->gpu_writable(address, page));
        check(!mapper.cpu_contains(address, page));
    }

    // AnyPS5 DirectMemory/Export.cpp QueryVirtualRange and sceKernelVirtualQuery.
    // One direct mapping splits a reservation into two unbacked intervals.
    services::ScopedVm vm;
    services::ScopedMap mapped;
    services::ScopedDirect direct;
    constexpr auto start = services::ScopedVm::base, output = slot + 64;
    constexpr uint32_t denied = 0x8002000d;
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(start));
    check(!vm.reserve(memory, slot, 4 * page, 0x10, page));
    check(!direct.dispatch(services::scoped_direct_nids[1], memory,
                           {.rdi=3*page, .rsi=page, .rdx=10, .rcx=slot}));
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(start + page));
    check(!mapped.map(*engine, {.rdi=slot, .rsi=2*page, .rdx=0x32, .rcx=0x10, .r8=page},
                      [&](auto a, auto n) { return vm.contains(a, n); },
                      [&](auto a, auto n) { return direct.contains(a, n); }));
    auto query = [&](uint64_t address, uint64_t flags, uint64_t out, uint64_t bytes) {
        return services::scoped_virtual_query(memory, {.rdi=address, .rsi=flags, .rdx=out, .rcx=bytes},
                                              vm, mapped, direct);
    };
    using Info = std::array<uint64_t, 9>;
    auto verify = [&](uint64_t address, uint64_t flags, const Info& expected, uint64_t bytes = 72) {
        std::array<uint8_t, 88> guard{}, observed{};
        guard.fill(0x5a);
        engine->write(output - 8, guard);
        check(!query(address, flags, output, bytes));
        const auto raw = std::bit_cast<std::array<uint8_t, 72>>(expected);
        std::copy_n(raw.begin(), std::min<uint64_t>(bytes, raw.size()), guard.begin() + 8);
        engine->read(output - 8, observed);
        check(observed == guard);
    };
    const Info backed{start + page, start + 3*page, page, (10ull << 32) | 0x33, 0x12};
    verify(start - 1, 1, {start, start + page});
    verify(start + page - 1, 0, {start, start + page});
    verify(start + page, 0, backed);
    verify(start + 3*page - 1, 0xfeed000000000001ull, backed, UINT64_MAX);
    verify(start + 3*page, 0, {start + 3*page, start + 4*page});
    for (auto bytes : {1, 17, 32, 33, 71})
        verify(start + 2*page, 0, backed, bytes);
    check(!query(start, 0, 0, 0));
    check(query(start, 2, 0, 72) == invalid);
    check(query(0x800000000000, 0, 0, 72) == denied);
    check(query(0x800000004000, 0, 0, 72) == invalid);
    check(query(start - 1, 0, output, 72) == denied);
    check(query(start + 4*page, 1, output, 72) == denied);
    std::array<uint8_t, 64> guard{}, observed{};
    guard.fill(0xad);
    engine->write(slot + page - guard.size(), guard);
    for (auto out : std::array<uint64_t, 4>{0, slot + page - 64, slot + page, UINT64_MAX - 6})
        check(query(start, 0, out, 72) == fault);
    engine->read(slot + page - guard.size(), observed);
    check(guard == observed && !engine->began_execution());

    // Release the middle page of one direct mapping. The reservation stays
    // intact and both surviving fragments retain their original protections.
    constexpr auto region = start + 4*page, middle = region + page, physical = 3*page;
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(region));
    check(!vm.reserve(memory, slot, 3*page, 0x10, page));
    auto allocate_at = [&](uint64_t offset, uint64_t length, uint32_t type) {
        check(!direct.dispatch(services::scoped_direct_nids[1], memory,
                               {.rdi=length, .rsi=page, .rdx=type, .rcx=slot}));
        std::array<uint8_t, 8> value{};
        engine->read(slot, value);
        check(std::bit_cast<uint64_t>(value) == offset);
    };
    auto map_at = [&](uint64_t address, uint64_t offset, uint64_t length, uint32_t prot) {
        engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(address));
        check(!mapped.map(*engine, {.rdi=slot, .rsi=length, .rdx=prot, .rcx=0x10, .r8=offset},
                          [&](auto a, auto n) { return vm.contains(a, n); },
                          [&](auto a, auto n) { return direct.contains(a, n); }));
    };
    allocate_at(physical, 3*page, 10);
    map_at(region, physical, 3*page, 0x32);
    check(mapped.fill(memory, region, 0xbc, 3*page) == region);
    check(mapped.mapped_bytes() == 5*page);
    check(mapped.release_direct(*engine, direct, physical + 1, page) == invalid);
    check(mapped.release_direct(*engine, direct, physical, page - 1) == invalid);
    constexpr uint32_t busy = 0x80020010;
    check(mapped.release_direct(*engine, direct, physical - page, 2*page) == busy);
    // An engine with no such VA rejects unmap. Neither ownership table
    // should publish the staged split when the backend refuses the request.
    auto empty_engine = cpu::unicorn();
    bool failed = false;
    try { (void)mapped.release_direct(*empty_engine, direct, physical + page, page); }
    catch (const std::invalid_argument& e) { failed = std::string_view(e.what()) == "invalid_data_unmap"; }
    check(failed);
    check(mapped.mapped_bytes() == 5*page && mapped.owns_virtual(region, 3*page) &&
          direct.contains(physical, 3*page) && engine->gpu_writable(region, 3*page));
    verify(start + 2*page, 0, backed);
    check(memory.read(middle, byte) == cpu::CopyResult::ok && byte[0] == 0xbc);
    check(!mapped.release_direct(*engine, direct, physical + page, page));
    check(mapped.mapped_bytes() == 4*page && vm.contains(region, 3*page) &&
          !mapped.overlaps_virtual(middle, page) && !mapped.overlaps_physical(physical + page, page) &&
          !direct.contains(physical + page, page) && !engine->gpu_readable(middle, page) &&
          !engine->gpu_writable(middle, page));
    verify(middle, 0, {middle, middle + page});
    for (auto at : {middle, middle + page - 1}) {
        check(memory.read(at, byte) == cpu::CopyResult::unmapped);
        check(memory.write(at, byte) == cpu::CopyResult::unmapped);
    }
    auto neighbors = [&] {
        for (auto delta : {uint64_t{0}, 2*page}) {
            const auto at = region + delta;
            check(direct.contains(physical + delta, page) && mapped.owns_virtual(at, page) &&
                  engine->gpu_readable(at, page) && engine->gpu_writable(at, page));
            verify(at, 0, {at, at + page, physical + delta, (10ull << 32) | 0x33, 0x12});
            check(memory.read(at, byte) == cpu::CopyResult::ok && byte[0] == 0xbc);
            check(memory.read(at + page - 1, byte) == cpu::CopyResult::ok && byte[0] == 0xbc);
        }
    };
    neighbors();
    allocate_at(physical + page, page, 3);
    map_at(middle, physical + page, page, 1);
    check(mapped.mapped_bytes() == 5*page && mapped.owns_virtual(middle, page) &&
          !engine->gpu_readable(middle, page) && !engine->gpu_writable(middle, page));
    check(memory.read(middle, byte) == cpu::CopyResult::ok && !byte[0]);
    check(memory.write(middle, byte) == cpu::CopyResult::protected_access);
    verify(middle, 0, {middle, middle + page, physical + page, (3ull << 32) | 1, 0x12});
    neighbors();

    // Adjacent virtual addresses installed separately remain distinct
    // backend records, even when their physical offsets are contiguous.
    constexpr auto pair = region + 3*page, offset = physical + 3*page;
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(pair));
    check(!vm.reserve(memory, slot, 2*page, 0x10, page));
    allocate_at(offset, 2*page, 10);
    map_at(pair, offset, page, 0x32);
    map_at(pair + page, offset + page, page, 0x32);
    check(mapped.release_direct(*engine, direct, offset, 2*page) == busy);
    check(mapped.mapped_bytes() == 7*page && direct.contains(offset, 2*page) &&
          engine->gpu_readable(pair, 2*page));
    check(!mapped.release_direct(*engine, direct, offset, page));
    check(!engine->gpu_readable(pair, page) && engine->gpu_writable(pair + page, page));
    check(!mapped.release_direct(*engine, direct, offset + page, page));
    check(mapped.mapped_bytes() == 5*page && !mapped.overlaps_virtual(pair, 2*page));

    // Large CPU-only memcpy crosses adjacent views within one reservation.
    // Both operands use separate mappings installed out of address order.
    constexpr auto span = 65*page, src = pair + 2*page, dst = src + span;
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(src));
    check(!vm.reserve(memory, slot, 2*span, 0x10, page));
    allocate_at(offset, 2*span, 3);
    map_at(src + page, offset + page, span - page, 0xc2);
    map_at(dst + span - page, offset + 2*span - page, page, 0xc2);
    map_at(src, offset, page, 0xc2);
    map_at(dst, offset + span, span - page, 0xc2);
    check(!mapped.owns_virtual(src, span) && !mapped.owns_virtual(dst, span));
    check(mapped.covers_virtual(src, span) && mapped.covers_virtual(dst, span));
    check(!mapped.covers_virtual(src, 0) && !mapped.covers_virtual(src, UINT64_MAX));
    check(!engine->gpu_readable(src, span) && !engine->gpu_writable(dst, span));
    std::vector<uint8_t> pattern(span), actual(span);
    for (size_t i = 0; i < pattern.size(); ++i)
        pattern[i] = static_cast<uint8_t>(i + i/page);
    check(memory.write(src, pattern) == cpu::CopyResult::ok);
    check(mapped.copy(memory, dst, src, span) == dst);
    check(memory.read(dst, actual) == cpu::CopyResult::ok && actual == pattern);
    const std::vector<uint8_t> sentinel(span, 0x5a);
    check(memory.write(dst, sentinel) == cpu::CopyResult::ok);
    auto reject_copy = [&](uint64_t to, uint64_t from, uint64_t size, std::string_view reason) {
        try { (void)mapped.copy(memory, to, from, size); }
        catch (const std::runtime_error& e) {
            check(e.what() == reason);
            check(memory.read(dst, actual) == cpu::CopyResult::ok && actual == sentinel);
            return;
        }
        throw std::runtime_error("unexpected_copy");
    };
    reject_copy(dst, src, 0, "unowned_direct_copy");
    reject_copy(dst, src, services::ScopedMap::fill_limit + 1, "unowned_direct_copy");
    reject_copy(dst, UINT64_MAX - 3, 8, "unowned_direct_copy");
    reject_copy(UINT64_MAX - 3, src, 8, "unowned_direct_copy");
    reject_copy(dst, slot, 8, "unowned_direct_copy");
    reject_copy(dst, dst - 4, 8, "overlapping_direct_copy");
    // The released pair between region and src is still reserved but unmapped.
    check(!mapped.covers_virtual(pair - 4, 2*page + 8));
    reject_copy(dst, pair - 4, 2*page + 8, "unowned_direct_copy");
    reject_copy(pair - 4, dst, 2*page + 8, "unowned_direct_copy");
    reject_copy(dst + span - 4, src, 8, "unowned_direct_copy");
    reject_copy(src + 1, src, span - 1, "overlapping_direct_copy");
    reject_copy(src, src + 1, span - 1, "overlapping_direct_copy");
    check(memory.read(src, actual) == cpu::CopyResult::ok && actual == pattern);
    // A protected final page must prevent even the writable prefix changing.
    engine->protect_data(dst + span - page, page, 4);
    reject_copy(dst, src, span, "memcpy_write_denied");
    engine->protect_data(dst + span - page, page, 6);
    // Simulate stale metadata after backend access is revoked independently.
    engine->unmap_data(src + span - page, page);
    reject_copy(dst, src, span, "memcpy_read_denied");
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
