#include "../../src/cpu/fex_memory.hpp"
#include "../../src/cpu/gpu_lease.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <sys/mman.h>
#include <unistd.h>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t page = 4096, gpu = 4 * page, base = 0x100004000, code = 0x180000;
using Word = std::array<uint8_t, 8>;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void reject(auto op) {
    try { op(); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("invalid unmap accepted");
}

void input_dependencies() {
    auto cpu = fexcore();
    cpu->map(base, gpu, 6);
    cpu->protect_data(base, gpu, 6);
    cpu->map(code, page, 5);
    // mov eax,[rdi]; int3; mov byte ptr [rdi],42; int3
    cpu->write(code, std::array<uint8_t, 7>{0x8b,0x07,0xcc,0xc6,0x07,42,0xcc});
    auto run = [&](uint64_t pc, uint64_t at) {
        const auto thread = cpu->create({.rip=pc, .rdi=at});
        const auto result = cpu->run(thread, 32, std::chrono::steady_clock::now() + 3s);
        check(result.reason == Reason::service, "input dependency guest dispatch");
        return result.state.rax;
    };
    constexpr auto at = base + page;
    constexpr GpuWriteRange input{at, 8, {}, true};
    const auto lease = pin_gpu(*cpu, at, 8, false).value();
    unsigned joins = 0;
    auto arm = [&](uint8_t expected) {
        check(cpu->defer_gpu_writes(std::array{input}, [&, expected] {
            ++joins;
            check(current_gpu(*cpu, lease, false) && lease.data()[0] == expected,
                  "input changed before join");
        }), "input fence refused");
    };
    check(run(code, at) == 0, "warm input load");
    arm(0);
    cpu->write(at - 1, std::array<uint8_t, 2>{7, 11});
    check(joins == 1 && lease.data()[0] == 11, "immediate crossing store");
    arm(11);
    Word bytes{};
    cpu->read(at, bytes);
    check(bytes[0] == 11 && run(code, at) == 11 && !cpu->defer_gpu_writes(std::array{input}, [] {}),
          "read/read conflict");
    run(code + 3, at + 8);
    check(cpu->memory().fill(at + 8, 0, 8) == CopyResult::ok && joins == 1, "unrelated write waited");
    run(code + 3, at);
    check(joins == 2 && lease.data()[0] == 42, "guest input mutation");

    auto joined = [&] { ++joins; };
    check(cpu->defer_gpu_writes(std::array{GpuWriteRange{at + 8, 1}, input}, joined), "adjacent fence");
    cpu->read(at, bytes);
    check(joins == 2, "adjacent output blocked read");
    cpu->read(at + 1, bytes);
    check(joins == 3, "crossing read missed adjacent writer");
    check(cpu->defer_gpu_writes(std::array{input, GpuWriteRange{at + 3, 1}, input}, joined), "alias fence");
    cpu->read(at, bytes);
    check(joins == 4, "overlapping writer treated as a reader");
    check(!cpu->defer_gpu_writes(std::array{GpuWriteRange{at, 8, 3, true}}, joined) &&
          !cpu->defer_gpu_writes(std::array{input, GpuWriteRange{base + gpu, 1, {}, true}}, joined),
          "invalid reader admitted");
    arm(42);
    cpu->protect_gpu_readonly(base, gpu);
    check(joins == 5 && !current_gpu(*cpu, lease, false), "input protection missed join");
    check(cpu->defer_gpu_writes(std::array{input}, joined), "read-only input rejected");
    cpu->unmap_data(base, gpu);
    cpu->map(base, gpu, 6);
    cpu->protect_data(base, gpu, 6);
    check(joins == 6 && !current_gpu(*cpu, lease, false) && run(code, at) == 0, "input followed remap");
    check(cpu->defer_gpu_writes(std::array{input}, joined), "final reader");
    cpu->finish_gpu_writes();
    cpu->finish_gpu_writes();
    check(joins == 7, "reader drain count");
}

void retained_versions() {
    auto cpu = fexcore();
    cpu->map(base, gpu, 6);
    cpu->protect_data(base, gpu, 6);
    cpu->map(code, page, 5);
    cpu->write(code, std::array<uint8_t, 3>{0x8b, 0x07, 0xcc}); // mov eax,[rdi]
    const auto at = base + page - 2;
    const auto first = pin_gpu(*cpu, at, 4, true).value();
    const auto second = pin_gpu(*cpu, at + 2, 4, true).value();
    unsigned conversions = 0;
    auto version = [&](const GpuLease& lease, uint32_t sequence) {
        return std::make_shared<GpuVersion>(GpuVersion{lease, sequence, {}, [&, lease, sequence] {
            ++conversions;
            std::fill_n(lease.data(), lease.size, uint8_t(sequence));
        }});
    };
    bool finished = false;
    check(cpu->defer_gpu_writes(std::array{GpuWriteRange{at, 1}}, [&] { finished = true; }),
          "missing ordinary submission");
    finish_submission(*cpu);
    check(finished, "submission barrier skipped ordinary work");
    auto old = version(first, 1);
    std::weak_ptr<const GpuVersion> lifetime = old;
    retain_gpu(*cpu, old);
    old.reset();
    finish_submission(*cpu);
    Word bytes{};
    cpu->read(at + first.size, bytes);
    check(!lifetime.expired() && !conversions, "disjoint read converted output");
    retain_gpu(*cpu, version(first, 2));
    reject([&] { retain_gpu(*cpu, version(first, 1)); });
    check(lifetime.expired() && gpu_version(*cpu) && gpu_version(*cpu)->sequence == 2 && !conversions,
          "replacement failed to inherit fence");
    const auto id = cpu->create({.rip=code, .rdi=at});
    const auto result = cpu->run(id, 32, std::chrono::steady_clock::now() + 3s);
    check(result.reason == Reason::service && result.state.rax == 0x02020202 &&
          conversions == 1 && !gpu_version(*cpu), "first guest load observed old bytes");

    retain_gpu(*cpu, version(first, 3));
    retain_gpu(*cpu, version(second, 4));
    check(conversions == 2 && gpu_version(*cpu) && gpu_version(*cpu)->sequence == 4, "overlap eviction");
    cpu->write(at + 3, std::array<uint8_t, 1>{9});
    cpu->read(at - 1, bytes);
    check(conversions == 3 && !gpu_version(*cpu) && bytes == Word{0,3,3,4,9,4,4,0},
          "partial store lost untouched bytes");
    retain_gpu(*cpu, version(first, 5));
    cpu->finish_gpu_writes();
    cpu->finish_gpu_writes();
    check(conversions == 4 && !gpu_version(*cpu), "duplicate final conversion");
    retain_gpu(*cpu, version(first, 6));
    cpu->unmap_data(base, gpu);
    check(conversions == 5 && !gpu_version(*cpu), "detach before conversion");
    cpu->map(base, gpu, 6);
    cpu->protect_data(base, gpu, 6);
    reject([&] { retain_gpu(*cpu, version(first, 7)); });
    auto bad = version(pin_gpu(*cpu, at, 4, true).value(), 8);
    bad->materialize = [] { throw std::invalid_argument("conversion failed"); };
    retain_gpu(*cpu, bad);
    reject([&] { cpu->read(at, bytes); });
    reject([&] { cpu->read(base, bytes); });
}

void gpu_leases() {
    auto cpu = fexcore();
    cpu->map(base, gpu, 6);
    constexpr auto at = base + page - 1;
    check(!pin_gpu(*cpu, at, 2, true), "CPU-only lease");
    cpu->protect_data(base, gpu, 6);
    auto lease = pin_gpu(*cpu, at, 2, true).value();
    check(lease.data() == lease.base + page - 1 && lease.size == 2 &&
          !pin_gpu(*cpu, base + gpu - 1, 2, false), "lease bounds");
    auto input = pin_gpu(*cpu, at, 2, false).value();
    bool consumed = false;
    check(cpu->defer_gpu_writes(std::array{GpuWriteRange{at, 2}}, [&] {
        check(input.data()[1] == 0, "input mutated before completion");
        consumed = true;
    }), "conservative input fence");
    cpu->write(at + 1, std::array<uint8_t, 1>{9});
    check(consumed && input.data()[1] == 9, "partial input mutation not ordered");
    auto alias = lease;
    ++alias.offset;
    check(!current_gpu(*cpu, alias, true), "lease offset mismatch");
    unsigned joins = 0;
    check(cpu->defer_gpu_writes(std::array{GpuWriteRange{at, 2}}, [&] {
        ++joins;
        check(current_gpu(*cpu, lease, true), "lease lost at retirement");
        lease.data()[1] = 17;
        commit_gpu(*cpu, lease);
    }), "lease fence rejected");
    check(current_gpu(*cpu, lease, true) && !pin_gpu(*cpu, at, 2, true), "pending lease");
    reject([&] { commit_gpu(*cpu, lease); });
    check(!joins, "premature publication");
    Word bytes{};
    cpu->read(at + 1, bytes);
    cpu->finish_gpu_writes();
    check(joins == 1 && bytes[0] == 17 && current_gpu(*cpu, lease, true), "lease visibility");

    cpu->protect_gpu_readonly(base, gpu);
    check(!pin_gpu(*cpu, at, 2, true) && pin_gpu(*cpu, at, 2, false) &&
          !current_gpu(*cpu, lease, false), "lease permissions");
    cpu->protect_data(base, gpu, 6);
    check(!current_gpu(*cpu, lease, true), "revoked lease revived");
    auto prior = pin_gpu(*cpu, at, 2, true).value();
    cpu->unmap_data(base, gpu);
    cpu->map(base, gpu, 6);
    cpu->protect_data(base, gpu, 6);
    auto fresh = pin_gpu(*cpu, at, 2, true).value();
    check(prior.owner != fresh.owner && !current_gpu(*cpu, prior, true) &&
          fresh.data()[1] == 0, "lease followed guest address reuse");
    reject([&] { commit_gpu(*cpu, prior); });
}

void watched_pages() {
    FexMemory memory;
    auto* data = memory.map(base, 4 * page, 6);
    const auto middle = base + page;
    FexMemory::Window window;
    check(window.access<true>(memory, base, 8) == data &&
          memory.lookup(middle, 8, 4) == data + page, "warm watched grants");
    const GpuWriteRange watch{middle + 3, 1};
    memory.watch_gpu_reads({&watch, 1});
    check(!memory.has_gpu_fences() && !memory.gpu_page(middle) &&
          !memory.ordinary_read(middle, 1) && !memory.lookup(middle - 1, 2, 6) &&
          !window.access<true>(memory, middle, 8), "cached watched grants");
    check(memory.host_lookup(middle, 8, 6) == data + page &&
          !memory.lookup(middle, 1, 4) && !memory.check_direct(middle, 1, false) &&
          window.access<true>(memory, base, 8) == data &&
          !window.access<false>(memory, middle, 1), "watched grant republished");
    const GpuWriteRange pending{base, 1};
    memory.fence_gpu_pages({&pending, 1});
    check(!memory.host_lookup(base, 1, 4) && !memory.lookup(middle, 1, 4),
          "watch replaced pending fence");
    memory.release_gpu_pages();
    check(memory.lookup(base, 1, 4) && !memory.lookup(middle, 1, 4), "watch lost on drain");
    const GpuWriteRange crossing{base + 3 * page - 1, 2};
    memory.watch_gpu_reads({&crossing, 1});
    check(memory.lookup(middle, 1, 6) && !memory.lookup(base + 2 * page, 1, 4) &&
          !memory.lookup(base + 3 * page, 1, 6), "watch replacement");
    const GpuWriteRange bad{UINT64_MAX, 2};
    reject([&] { memory.watch_gpu_reads({&bad, 1}); });
    check(!memory.lookup(base + 2 * page, 1, 4), "invalid watch lost old set");
    memory.unmap_data(base + 3 * page, page, [] {});
    memory.map(base + 3 * page, page, 4);
    check(!memory.lookup(base + 3 * page, 1, 4) &&
          !memory.host_lookup(base + 3 * page, 1, 6), "watch or permission lost");
    memory.watch_gpu_reads({});
    check(memory.lookup(base + 3 * page, 1, 4), "watch removal");
}

void shared_registration() {
    FexMemory memory;
    constexpr auto length = 3 * page;
    const auto host = uint64_t(getpagesize());
    auto* ptr = memory.map(base, length, 6);
    memory.map(base + length, page, 5);
    memory.map_gpu_only(base + length + page, page);
    auto span = memory.shared_span(base + page - 1, 2, true);
    check(span && span->base == ptr && span->offset == page - 1 && span->size == 2 &&
          span->guest_length == length && span->host_length == (length + host - 1) / host * host &&
          uintptr_t(span->base) % host == 0 && span->permissions == 6, "shared host extent");
    auto tail = memory.shared_span(base + length - 1, 1, false);
    check(tail && tail->owner == span->owner && tail->generation == span->generation &&
          tail->offset == length - 1, "shared tail");
    check(!memory.shared_span(base, 0, false) && !memory.shared_span(base - 1, 1, false) &&
          !memory.shared_span(base + length - 1, 2, false) &&
          !memory.shared_span(base, UINT64_MAX, false) &&
          !memory.shared_span(UINT64_MAX, 2, false) &&
          !memory.shared_span(base + length, 1, false) &&
          !memory.shared_span(base + length + page, 1, false), "invalid shared span");
    const GpuWriteRange fence{base, 1};
    memory.fence_gpu_pages({&fence, 1});
    check(!memory.shared_span(base, 1, false), "fenced allocation");
    memory.release_gpu_pages();
    memory.protect(base + page, page, 4);
    check(!memory.shared_span(base, 1, true), "mixed allocation");
    memory.protect(base, length, 4);
    auto ro = memory.shared_span(base, length, false);
    check(ro && ro->permissions == 4 && ro->generation != span->generation &&
          !memory.shared_span(base, 1, true), "read-only generation");
    memory.unmap_data(base + page, page, [] {});
    memory.map(base + page, page, 6);
    auto fresh = memory.shared_span(base + page, page, true);
    check(fresh && fresh->owner != span->owner && fresh->generation != ro->generation &&
          !memory.shared_span(base, 1, false) && !memory.shared_span(base + 2 * page, 1, false),
          "sliced reservation or reused address");
    std::weak_ptr<const void> retained = fresh->owner;
    memory.unmap_data(base + page, page, [] {});
    check(!retained.expired(), "reservation lost");
    fresh.reset();
    check(retained.expired(), "reservation leaked");
}

void budget_and_residency() {
    // Exceed 32-bit offsets without writing a dense guest image.
    constexpr auto span = 5ull << 30;
    FexMemory memory(span);
    auto* ptr = memory.map(base, span, 6);
    check(memory.mapped_bytes() == span, "mapping accounting");
    bool blocked = false;
    try { memory.map(base + span, page, 6); }
    catch (const std::runtime_error& e) { blocked = std::string_view(e.what()) == "fex_mapping_limit"; }
    check(blocked && memory.mapped_bytes() == span, "mapping budget");
    auto resident = [&] {
        const auto host_page = getpagesize();
        constexpr uint64_t chunk = 64ull << 20;
        std::vector<char> pages(chunk / host_page);
        size_t total = 0;
        for (size_t i = 0; i < span; i += chunk) {
            check(mincore(ptr + i, chunk, pages.data()) == 0, "mincore failed");
            total += std::ranges::count_if(pages, [](auto p) { return p & MINCORE_INCORE; });
        }
        return total;
    };
    const auto cold = resident();
    ptr[0] = 9;
    ptr[span - 1] = 11;
    ptr[1ull << 32] = 12;
    const auto touched = resident();
    std::fprintf(stderr, "FEX_SPARSE bytes=%llu cold_pages=%zu touched_pages=%zu\n", span, cold, touched);
    check(!cold && touched <= 8 && touched >= 1, "eagerly backed pages");
    constexpr auto hole = 1ull << 32;
    memory.unmap_data(base + gpu, hole, [] {});
    check(memory.mapped_bytes() == span - hole && !memory.lookup(base + hole, 1, 4), "wide hole");
    auto* next = memory.map(base + gpu, hole, 6);
    check(next[hole - gpu] == 0 && ptr[0] == 9 && ptr[span - 1] == 11, "fresh sparse remap");
    memory.discard_unpublished(base + gpu, hole);
    check(memory.mapped_bytes() == span - hole, "rollback budget");
    memory.unmap_data(base, gpu, [] {});
    memory.unmap_data(base + gpu + hole, span - gpu - hole, [] {});
    check(!memory.mapped_bytes(), "unmap budget");

    // Exercise the same width through Unicorn's borrowed-memory API, including
    // removal spanning the 4 GiB boundary while preserving both end fragments.
    auto cpu = shared_unicorn(memory);
    cpu->map(base, span, 6);
    ptr = memory.lookup(base, span, 6);
    check(ptr && resident() == 0, "shared mapping committed user data");
    check(cpu->memory().write(base + hole, Word{42}) == CopyResult::ok && ptr[hole] == 42,
          "wide guest store");
    cpu->unmap_data(base + gpu, hole);
    check(!memory.lookup(base + hole, 1, 4) && memory.mapped_bytes() == span - hole,
          "shared wide unmap");
    cpu->map(base + gpu, hole, 6);
    Word replacement{1};
    check(cpu->memory().read(base + hole, replacement) == CopyResult::ok && replacement == Word{},
          "shared wide reuse");
}

void shared_views() {
    FexMemory memory;
    auto cpu = shared_unicorn(memory);
    cpu->map(base, gpu, 6);
    auto* p = memory.lookup(base, gpu, 6);
    p[0] = 11;
    p[page] = 12;
    p[2 * page] = 13;
    FexMemory::Window w;
    check(w.access<true>(memory, base + page, 4) == p + page, "no window");
    const auto epoch = memory.text_epoch();
    bool rejected = false;
    try { memory.unmap_data(base + page, page, [] { throw std::runtime_error("detach"); }); }
    catch (const std::runtime_error&) { rejected = true; }
    check(rejected && memory.text_epoch() == epoch && memory.mapped_bytes() == gpu &&
          *w.access<true>(memory, base + page, 4) == 12, "failed detach changed mapping");

    cpu->unmap_data(base + page, page);
    check(memory.text_epoch() != epoch && !memory.lookup(base + page, 1, 4) &&
          !memory.lookup(base + page - 1, 2, 4) && !memory.text(base + page) &&
          !w.access<false>(memory, base + page, 1), "stale translation");
    w.borrow_writable(memory, [](auto...) { throw std::runtime_error("stale native grant"); });
    check(*memory.lookup(base, 1, 4) == 11 && *memory.lookup(base + 2 * page, 1, 4) == 13,
          "lost neighbors on shared host page");
    check(cpu->memory().write(base + page - 1, Word{1}) == CopyResult::unmapped && !p[page - 1],
          "partial service store");
    cpu->map(base + page, page, 4);
    check(w.access<false>(memory, base + page, 1) && !*memory.lookup(base + page, 1, 4) &&
          !w.access<true>(memory, base + page, 1), "stale permissions on reused address");
    // protect_data joins CheckedMemory records even when backed by distinct
    // uc_mem_map_ptr allocations. Unmap the resulting record atomically.
    cpu->protect_data(base, gpu, 6);
    cpu->unmap_data(base, gpu);
    check(memory.mapped_bytes() == 0 && !memory.lookup(base, 1, 4) && !memory.lookup(base + page, 1, 4) &&
          !memory.lookup(base + 2 * page, 1, 4), "multiple allocations retained");
}

void device_storage(Engine& cpu) {
    cpu.map(code,page,5);
    cpu.write(code,std::array<uint8_t,4>{0x48,0x8b,0x07,0xcc});
    cpu.write(code+8,std::array<uint8_t,4>{0x48,0x89,0x07,0xcc});
    auto run = [&](uint64_t pc, uint64_t at) {
        auto id = cpu.create({.rip=pc,.rax=13,.rdi=at});
        return cpu.run(id,64,std::chrono::steady_clock::now()+3s);
    };
    reject([&] { cpu.map_gpu_only(base,page); });
    cpu.map_gpu_only(base,3*gpu);
    cpu.map_gpu_only(base+3*gpu,gpu);
    cpu.map(base+4*gpu,gpu,6);
    cpu.protect_data(base+4*gpu,gpu,6);
    check(cpu.gpu_writable(base,5*gpu),"mixed visibility");
    for (auto overlap : {base,base+gpu,base+3*gpu}) {
        bool denied = false;
        try { cpu.map(overlap,page,6); }
        catch (const std::runtime_error&) { denied = true; }
        check(denied,"device overlap");
    }
    Word data{1,2,3,4,5,6,7,8}, got{};
    for (auto boundary : {base+3*gpu,base+4*gpu}) {
        cpu.write(boundary-4,data);
        cpu.read(boundary-4,got);
        check(got==data && cpu.memory().read(boundary-4,got)==CopyResult::protected_access,
              "crossing device access");
    }
    for (auto pc : {code,code+8,base}) {
        const auto e = run(pc,base);
        check(e.reason==Reason::fault && e.fault_address==base && e.state.rip==pc,
              "CPU accessed device backing");
    }
    unsigned retired = 0;
    check(cpu.defer_gpu_writes(std::array{GpuWriteRange{base,8}},[&] {
        ++retired;
        cpu.write(base,data);
    }),"device fence rejected");
    cpu.read(base,got);
    check(retired==1 && got==data,"device synchronization");
    cpu.unmap_data(base+gpu,gpu);
    check(!cpu.gpu_readable(base+gpu,1),"device hole");
    cpu.map_gpu_only(base+gpu,gpu);
    cpu.read(base+gpu,got);
    check(got==Word{},"device remap not zero");
    cpu.read(base+3*gpu-4,got);
    check(got==data,"device suffix shifted");
    // Attach three independently owned regions at once, then split.
    cpu.protect_data(base,3*gpu,6);
    check(run(code,base).state.rax==std::bit_cast<uint64_t>(data),"device materialization");
    cpu.protect_gpu_only(base+gpu,gpu);
    check(run(code,base+gpu).reason==Reason::fault,"device reprotection");
    cpu.unmap_data(base+gpu,gpu);
    cpu.unmap_data(base+3*gpu,gpu);
    cpu.map(base+3*gpu,gpu,6);
    check(run(code,base+3*gpu).state.rax==0,"stale backing after CPU reuse");
}

void device_aliases() {
    constexpr auto size = 4*gpu, second = base+size, third = second+size, other = base-size;
    constexpr std::array group{third,base,second};
    Word data{1,2,3,4,5,6,7,8}, got{};
    auto plain = unicorn();
    plain->map_gpu_only(base,size);
    check(!plain->map_gpu_alias(second,base,size) &&
          !plain->unmap_gpu_aliases(std::array{base,second},size) &&
          plain->gpu_writable(base,size) && !plain->gpu_readable(second,1),"unsupported alias");

    FexMemory memory(2*size+page);
    auto cpu = shared_unicorn(memory);
    cpu->map(code,page,5);
    cpu->write(code,std::array<uint8_t,4>{0x48,0x8b,0x07,0xcc});
    cpu->map_gpu_only(base,size);
    cpu->map_gpu_only(other,size);
    check(!cpu->map_gpu_alias(second,base,gpu) && !cpu->map_gpu_alias(second,base+gpu,size) &&
          !cpu->map_gpu_alias(base+gpu,base,size) && !cpu->map_gpu_alias(other,base,size) &&
          !cpu->map_gpu_alias(second+page,base,size) && !cpu->map_gpu_alias(second,base,0) &&
          !cpu->gpu_readable(second,1),"invalid alias admitted");
    cpu->set_prt_ranges(std::array{PrtRange{second+gpu,gpu}});
    check(!cpu->map_gpu_alias(second,base,size) && !cpu->gpu_writable(second+gpu,gpu),
          "alias displaced sparse range");
    cpu->set_prt_ranges({});
    unsigned joins = 0;
    check(cpu->defer_gpu_writes(std::array{GpuWriteRange{base,8}},[&] {
        ++joins;
        cpu->write(base,data);
    }),"original fence");
    check(cpu->map_gpu_alias(second,base,size) && joins==1,"device alias did not join");
    check(cpu->map_gpu_alias(third,second,size) && memory.mapped_bytes()==2*size+page,
          "alias chain charged duplicate backing");
    check(!cpu->map_gpu_alias(second,other,size),"alias replaced live view");
    cpu->read(third,got);
    check(got==data,"missing original bytes");
    cpu->write(second+size-8,data);
    for (auto at : group) {
        cpu->read(at+size-8,got);
        check(got==data && cpu->gpu_writable(at,size) && cpu->gpu_readable(at,size),"incoherent alias");
        check(cpu->memory().read(at,got)==CopyResult::protected_access &&
              cpu->memory().write(at,Word{})==CopyResult::protected_access &&
              cpu->memory().fill(at,1,size)==CopyResult::protected_access &&
              !memory.lookup(at,1,4) && !memory.lookup(at,1,2) && !memory.text(at) &&
              !pin_gpu(*cpu,at,8,true),"alias guest access");
        auto id = cpu->create({.rip=code,.rdi=at});
        auto fault = cpu->run(id,64,std::chrono::steady_clock::now()+3s);
        check(fault.reason==Reason::fault && fault.fault_address==at,"guest loaded device alias");
        reject([&]{ cpu->protect_data(at,gpu,6); });
        reject([&]{ cpu->protect_gpu_readonly(at,size); });
        reject([&]{ cpu->unmap_data(at,size); });
        reject([&]{ cpu->unmap_data(at+gpu,gpu); });
        check(!cpu->defer_gpu_writes(std::array{GpuWriteRange{at+1,1}},[]{}),"alias fence");
    }
    check(cpu->gpu_writable(base-1,2) &&
          !cpu->defer_gpu_writes(std::array{GpuWriteRange{base-1,2}},[]{}),"crossing alias fence");
    constexpr auto extra = third+size, last = extra+size;
    check(cpu->map_gpu_alias(extra,other,size) && cpu->map_gpu_alias(last,extra,size),"second group");
    check(!cpu->unmap_gpu_aliases(std::array{base,second},size) &&
          !cpu->unmap_gpu_aliases(std::array{base,second,second},size) &&
          !cpu->unmap_gpu_aliases(std::array{base,other,third},size) &&
          !cpu->unmap_gpu_aliases(group,gpu),"incomplete alias release");
    const auto epoch = memory.text_epoch();
    bool failed = false;
    try { memory.unmap_gpu_aliases(group,size,[]{ throw std::runtime_error("detach"); }); }
    catch (const std::runtime_error&) { failed = true; }
    check(failed && memory.text_epoch()==epoch && memory.mapped_bytes()==2*size+page,
          "failed detach mutated device storage");
    check(cpu->unmap_gpu_aliases(std::array{other,extra,last},size) && memory.has_gpu_aliases() &&
          memory.mapped_bytes()==size+page && !cpu->gpu_readable(other,1),"independent release");
    cpu->map_gpu_only(other,size);
    check(cpu->defer_gpu_writes(std::array{GpuWriteRange{other,8}},[&] {
        ++joins;
        check(!cpu->unmap_gpu_aliases(group,size),"retirement detached aliases");
        for (auto at : group) {
            cpu->read(at,got);
            check(got==data,"failed release changed alias");
        }
    }),"unrelated device fence");
    check(cpu->unmap_gpu_aliases(group,size) && joins==2 && !memory.has_gpu_aliases() &&
          memory.mapped_bytes()==size+page && cpu->gpu_writable(other,size),"group release");
    for (auto at : group)
        check(!cpu->gpu_readable(at,1) && cpu->memory().read(at,got)==CopyResult::unmapped,
              "stale device alias");
    check(!cpu->map_gpu_alias(second,base,size) && !cpu->unmap_gpu_aliases(group,size),
          "retired alias reused");
    cpu->map(second,size,6);
    check(cpu->memory().read(second,got)==CopyResult::ok && got==Word{} &&
          !cpu->map_gpu_alias(base,second,size),"stale backing on CPU reuse");
    cpu->protect_gpu_only(second,size);
    check(!cpu->map_gpu_alias(base,second,size),"aliased attached CPU storage");
    cpu->unmap_data(other+gpu,size-gpu);
    check(!cpu->map_gpu_alias(base,other,gpu),"aliased surviving fragment");
}

void module_segments(Engine& cpu) {
    constexpr auto first = base + 2 * page, second = first + 2 * page;
    cpu.map(code, page, 5);
    cpu.write(code, std::array<uint8_t, 4>{0x48,0x89,0x07,0xcc}); // mov [rdi],rax
    auto run = [&](uint64_t pc, uint64_t at = 0) {
        const auto thread = cpu.create({.rip=pc, .rax=UINT64_MAX, .rdi=at});
        return cpu.run(thread, 32, std::chrono::steady_clock::now() + 3s);
    };
    cpu.map_tail(first, 17);
    check(run(code, first + 9).reason == Reason::service, "first writable tail");

    // Install a second image while paused. Its mapping and hook must be
    // independent of the first, including after removing one of them.
    cpu.map_tail(second, 93);
    cpu.map(base, 2 * page, 5);
    cpu.write(base, std::array<uint8_t, 6>{0xb8,7,0,0,0,0xcc});
    check(run(base).state.rax == 7, "module entry");
    reject([&] { cpu.unmap_data(base, 2 * page); });
    reject([&] { cpu.unmap_module_segment(base, page); });
    reject([&] { cpu.unmap_module_segment(base + page, page); });
    reject([&] { cpu.unmap_module_segment(first, 16); });
    reject([&] { cpu.unmap_module_segment(first, page); });
    reject([&] { cpu.unmap_module_segment(second, 0); });
    auto boundary = [&](uint64_t end) {
        Word bytes{};
        check(cpu.memory().write(end - 8, Word{}) == CopyResult::ok, "tail seed");
        const auto result = run(code, end - 4);
        check(result.reason == Reason::fault && result.fault_address == end &&
              cpu.memory().read(end - 8, bytes) == CopyResult::ok && bytes == Word{},
              "module tail boundary");
    };
    boundary(first + 17);
    boundary(second + 93);
    cpu.unmap_module_segment(first, 17);
    Word bytes{};
    check(cpu.memory().read(first, bytes) == CopyResult::unmapped, "detached tail readable");
    cpu.map(first, page, 6);
    check(run(code, first + 17).reason == Reason::service, "stale tail hook");
    boundary(second + 93);
    cpu.unmap_module_segment(first, page);
    cpu.unmap_module_segment(second, 93);
    cpu.unmap_module_segment(base, 2 * page);
    check(run(base).reason == Reason::fault, "stale module execution");
    cpu.map(base, page, 5);
    cpu.write(base, std::array<uint8_t, 6>{0xb8,9,0,0,0,0xcc});
    const auto fresh = run(base);
    check(fresh.reason == Reason::service && fresh.state.rax == 9, "stale reloaded module");
}

void guest(Engine& cpu) {
    constexpr auto middle = base + gpu;
    cpu.map(code, page, 5);
    cpu.map(base, 3 * gpu, 6);
    cpu.map_tail(base + 3 * gpu, 17);
    cpu.protect_data(base, 3 * gpu, 6);
    cpu.write(code, std::array<uint8_t, 4>{0x48,0x8b,0x07,0xcc});    // mov rax,[rdi]
    cpu.write(code + 8, std::array<uint8_t, 4>{0x48,0x89,0x07,0xcc}); // mov [rdi],rax
    cpu.write(code + 16, std::array<uint8_t, 2>{0xff,0x27});         // jmp [rdi]
    cpu.write(code + 32, std::array<uint8_t, 6>{0xb8,7,0,0,0,0xcc});
    cpu.write(code + 48, std::array<uint8_t, 6>{0xb8,9,0,0,0,0xcc});
    auto run = [&](uint64_t offset, uint64_t value = 0) {
        auto id = cpu.create({.rip=code + offset, .rax=value, .rdi=middle});
        return cpu.run(id, 64, std::chrono::steady_clock::now() + 3s);
    };
    for (int i = 0; i < 4; ++i) {
        check(run(8, code + 32).reason == Reason::service && run(0).state.rax == code + 32 &&
              run(16).state.rax == 7, "warm dispatch");
    }
    reject([&] { cpu.unmap_data(code, page); });
    reject([&] { cpu.unmap_data(middle, 0); });
    reject([&] { cpu.unmap_data(middle, page); });
    reject([&] { cpu.unmap_data(base + 3 * gpu, page); });
    reject([&] { cpu.unmap_data(base, 4 * gpu); });
    reject([&] { cpu.unmap_data(UINT64_MAX - page + 1, page); });
    check(run(16).state.rax == 7, "failed unmap invalidated guest");

    // Revoke a warm page while retaining privileged GPU backing. No
    // translated loads, stores, or cached indirect targets may survive.
    reject([&] { cpu.protect_gpu_only(middle, page); });
    reject([&] { cpu.protect_gpu_only(base, 4 * gpu); });
    cpu.map(base + 4 * gpu, gpu, 0);
    reject([&] { cpu.protect_gpu_only(base + 4 * gpu, gpu); });
    reject([&] { cpu.protect_data(base + 4 * gpu, gpu, 6); });
    cpu.protect_gpu_only(middle,gpu);
    check(cpu.gpu_readable(base,3*gpu) && cpu.gpu_writable(base,3*gpu), "gpu-only split");
    Word visible{};
    cpu.write(middle,std::bit_cast<Word>(code + 48));
    cpu.read(middle,visible);
    check(std::bit_cast<uint64_t>(visible) == code + 48, "lost privileged access");
    check(cpu.memory().read(middle,visible) == CopyResult::protected_access &&
          cpu.memory().write(middle,Word{}) == CopyResult::protected_access &&
          cpu.memory().write(middle-1,Word{9}) == CopyResult::protected_access &&
          cpu.memory().read(middle-1,visible) == CopyResult::protected_access, "guest data access");
    for (auto offset : {0,8,16}) {
        auto e = run(offset);
        check(e.reason == Reason::fault && e.fault_address == middle && e.state.rip == code+offset,
              "gpu-only operand did not fault");
    }
    auto id = cpu.create({.rip=middle});
    auto exec = cpu.run(id,64,std::chrono::steady_clock::now()+3s);
    check(exec.reason == Reason::fault && exec.fault_address == middle, "gpu-only execution");
    cpu.protect_data(middle,gpu,6);
    check(run(16).state.rax == 9 && run(8,code+32).reason == Reason::service,
          "restored access or stale indirect target");
    cpu.protect_gpu_only(base, gpu);
    cpu.unmap_data(base, gpu);
    cpu.map(base,gpu,6);
    cpu.protect_data(base,3*gpu,6);

    int pubs = 0;
    check(cpu.defer_gpu_writes(std::array{GpuWriteRange{middle, 8}}, [&] {
        ++pubs;
        bool blocked = false;
        try { cpu.unmap_data(middle, gpu); }
        catch (const std::logic_error& e) { blocked = std::string_view(e.what()) == "unmap_during_retirement"; }
        check(blocked, "callback detached live operand");
        Word v{};
        check(cpu.memory().read(middle, v) == CopyResult::ok && std::bit_cast<uint64_t>(v) == code + 32,
              "retired after detach");
    }), "missing GPU fence");
    cpu.unmap_data(middle, gpu);
    check(pubs == 1 && !cpu.gpu_readable(middle, 1) && cpu.gpu_writable(base, gpu) &&
          cpu.gpu_writable(middle + gpu, gpu), "GPU mapping split");
    reject([&] { cpu.unmap_data(middle, gpu); });
    for (auto pc : {0, 8, 16}) {
        auto e = run(pc);
        check(e.reason == Reason::fault && e.fault_address == middle && e.state.rip == code + pc,
              "unmapped operand was not a precise guest fault");
    }
    cpu.map(middle, gpu, 6);
    auto fresh = run(0);
    check(fresh.reason == Reason::service && fresh.state.rax == 0 && !cpu.gpu_readable(middle, 1),
          "mapping inherited state");
    check(run(8, code + 48).reason == Reason::service && run(16).state.rax == 9,
          "stale indirect target");
}
}

int main() try {
    input_dependencies();
    retained_versions();
    gpu_leases();
    watched_pages();
    shared_registration();
    budget_and_residency();
    shared_views();
    device_storage(*unicorn());
    device_storage(*fexcore());
    device_aliases();
    module_segments(*unicorn());
    module_segments(*fexcore());
    guest(*unicorn());
    guest(*fexcore());
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
