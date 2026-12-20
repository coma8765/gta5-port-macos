#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <thread>
#ifdef PS5_TEST_RO_TLB
#include <unicorn/x86-checked-guard.h>
#endif

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t page = 16 * 1024, base = 0x100000, code = 0x400000;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void reject(Engine& cpu, uint64_t address, uint64_t size, unsigned flags) {
    try {
        cpu.protect_data(address, size, flags);
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("accepted invalid guest protection");
}

Exit run(Engine& cpu, uint64_t pc, uint64_t destination) {
    auto id = cpu.create({.rip = pc, .rdi = destination});
    return cpu.run(id, 4, std::chrono::steady_clock::now() + 1s);
}

void transitions() {
    auto cpu = unicorn();
    cpu->map(code, page, 5);
    // mov byte ptr [rdi], 42; int3
    cpu->write(code, std::array<uint8_t, 4>{0xc6, 0x07, 0x2a, 0xcc});
    cpu->map(base, 3 * page, 6);
    auto& memory = cpu->memory();
    constexpr auto target = base + page;
    constexpr std::array<uint8_t, 1> marker{7};
    check(!cpu->gpu_readable(target, 1), "mapping alone granted GPU access");
    check(run(*cpu, code, target).reason == Reason::service, "initial store");
    cpu->protect_data(target, page, 4);
    check(cpu->gpu_readable(target, page) && cpu->gpu_readable(target + 7, 12), "GPU subrange");
    check(!cpu->gpu_readable(target - 1, 2) && !cpu->gpu_readable(target + page - 1, 2),
          "GPU permission escaped the protected interval");
    check(!cpu->gpu_readable(target, 0) && !cpu->gpu_readable(target, UINT64_MAX), "GPU range overflow");
    check(memory.write(target - 1, marker) == CopyResult::ok &&
          memory.write(target + page, marker) == CopyResult::ok, "outer fragments changed");
    check(memory.write(target - 1, std::array<uint8_t, 2>{1, 2}) == CopyResult::protected_access,
          "partially protected store succeeded");
    const auto fault = run(*cpu, code, target);
    check(fault.reason == Reason::fault && fault.detail == "write_protected" &&
          fault.fault_address == target, "guest write permission");
    std::array<uint8_t, 2> bytes{};
    check(memory.read(target - 1, bytes) == CopyResult::ok && bytes == std::array<uint8_t, 2>{7, 42},
          "store failure changed data");
    cpu->protect_data(base, 3 * page, 6);
    check(cpu->gpu_readable(base, 3 * page), "joined GPU span");
    check(memory.write(target, marker) == CopyResult::ok &&
          run(*cpu, code, target).reason == Reason::service, "guest write permission restoration");
    check(run(*cpu, target, 0).detail == "execute_protected", "data executable");
    cpu->protect_data(target, page, 4);
    check(cpu->gpu_readable(base, 3 * page), "splitting removed GPU permission");
    check(memory.write(base, marker) == CopyResult::ok &&
          memory.write(target, marker) == CopyResult::protected_access, "checked permission split");
}

#ifdef PS5_TEST_RO_TLB
// Reuse one translated load/store pair across cold fills, a conflicting
// page, hook changes, permission changes and replacement backing.
void refill_transitions() {
    constexpr uint64_t first = base + 4096, other = first + (1ull << 35);
    uc_x86_checked_guard guard{};
    guard.eligible = [](const uint8_t*, size_t) { return false; };
    uc_engine* uc{};
    check(uc_open(UC_ARCH_X86, UC_MODE_64, &uc) == UC_ERR_OK, "open refill engine");
    check(uc_x86_set_checked_guard_v3(uc, &guard) == UC_ERR_OK, "refill guard");
    constexpr uint8_t ops[]{0x8b, 0x07, 0x89, 0x47, 0x04}; // eax = [rdi]; [rdi+4] = eax
    check(uc_mem_map(uc, code, 4096, UC_PROT_READ | UC_PROT_EXEC) == UC_ERR_OK &&
          uc_mem_write(uc, code, ops, sizeof(ops)) == UC_ERR_OK, "prepare refill code");
    const auto map = [&](uint64_t page_address, uint32_t value) {
        check(uc_mem_map(uc, page_address, 4096, UC_PROT_READ | UC_PROT_WRITE) == UC_ERR_OK &&
              uc_mem_write(uc, page_address, &value, sizeof(value)) == UC_ERR_OK, "prepare refill data");
    };
    const auto step = [&](uint64_t at) {
        check(uc_reg_write(uc, UC_X86_REG_RDI, &at) == UC_ERR_OK, "set refill address");
        return uc_emu_start(uc, code, code + sizeof(ops), 0, 0);
    };
    const auto copy = [&](uint64_t at, uint32_t expected) {
        uint32_t value{};
        check(step(at) == UC_ERR_OK &&
              uc_mem_read(uc, at + 4, &value, sizeof(value)) == UC_ERR_OK && value == expected,
              "wrong refill result");
    };
    map(first, 13);
    map(other, 27);
    copy(first, 13);
    copy(first, 13);
    copy(other, 27);
    copy(first, 13);

    struct Hits { unsigned reads{}, after{}, writes{}; } hits;
    const auto observe = +[](uc_engine*, uc_mem_type type, uint64_t, int, int64_t, void* arg) {
        auto& h = *static_cast<Hits*>(arg);
        if (type == UC_MEM_READ) ++h.reads;
        if (type == UC_MEM_READ_AFTER) ++h.after;
        if (type == UC_MEM_WRITE) ++h.writes;
    };
    uc_hook hook{};
    check(uc_hook_add(uc, &hook, UC_HOOK_MEM_READ | UC_HOOK_MEM_READ_AFTER | UC_HOOK_MEM_WRITE,
                      reinterpret_cast<void*>(observe), &hits, first, first + 7) == UC_ERR_OK,
          "add refill hook");
    copy(first, 13);
    copy(other, 27);
    copy(first, 13);
    check(hits.reads == 2 && hits.after == 2 && hits.writes == 2, "missed refill hooks");
    check(uc_hook_del(uc, hook) == UC_ERR_OK, "remove refill hook");
    copy(first, 13);
    check(hits.reads == 2 && hits.after == 2 && hits.writes == 2, "stale refill hook");
    check(uc_mem_protect(uc, first, 4096, UC_PROT_READ) == UC_ERR_OK &&
          step(first) == UC_ERR_WRITE_PROT, "refill bypassed write revocation");
    check(uc_mem_unmap(uc, first, 4096) == UC_ERR_OK && step(first) == UC_ERR_READ_UNMAPPED,
          "refill after unmap");
    map(first, 39);
    copy(first, 39);
    check(uc_close(uc) == UC_ERR_OK, "close refill engine");
}

// Put a host-only guard page between contiguous guest pages. A mistaken
// direct crossing now produces observable wrong bytes instead of depending
// on whether two host allocations happened to be adjacent.
void unaligned_refills(bool checked) {
    constexpr uint64_t data = base + 4096, edge = data + 4096;
    alignas(4096) std::array<uint8_t, 3 * 4096> backing{};
    uc_x86_checked_guard guard{};
    guard.eligible = [](const uint8_t*, size_t) { return false; };
    uc_engine* uc{};
    check(uc_open(UC_ARCH_X86, UC_MODE_64, &uc) == UC_ERR_OK, "open unaligned engine");
    if (checked)
        check(uc_x86_set_checked_guard_v3(uc, &guard) == UC_ERR_OK, "unaligned guard");
    constexpr unsigned rw = UC_PROT_READ | UC_PROT_WRITE;
    constexpr uint8_t ops[]{0x8b, 0x07, 0x90, 0x90, 0x89, 0x07}; // mov eax,[rdi] ; pad ; mov [rdi],eax
    check(uc_mem_map(uc, code, 4096, UC_PROT_READ | UC_PROT_EXEC) == UC_ERR_OK &&
          uc_mem_write(uc, code, ops, sizeof(ops)) == UC_ERR_OK &&
          uc_mem_map_ptr(uc, data, 4096, rw, backing.data()) == UC_ERR_OK &&
          uc_mem_map_ptr(uc, edge, 4096, rw, backing.data() + 8192) == UC_ERR_OK,
          "unaligned mappings");

    struct Trace {
        uint64_t address{};
        unsigned count{};
        bool wrong{};
    } trace;
    // Use the public Unicorn memory access hooks to watch the range.
    const auto observe = +[](uc_engine*, uc_mem_type type, uint64_t address, int size,
                             int64_t value, void* user) {
        auto& t = *static_cast<Trace*>(user);
        constexpr std::array types{UC_MEM_READ, UC_MEM_READ_AFTER, UC_MEM_WRITE};
        if (address != t.address || size != 4 || t.count >= types.size() ||
            type != types[t.count] || (type == UC_MEM_READ_AFTER && value != 0x44332211) ||
            (type == UC_MEM_WRITE && value != 0x78654321)) t.wrong = true;
        ++t.count;
    };
    uc_hook hook{};
    for (bool hooked : {false, true}) {
        if (hooked)
            check(uc_hook_add(uc, &hook, UC_HOOK_MEM_READ | UC_HOOK_MEM_READ_AFTER | UC_HOOK_MEM_WRITE,
                              reinterpret_cast<void*>(observe), &trace, edge - 8, edge - 1) == UC_ERR_OK,
                  "unaligned hooks");
        // The first dword ends one byte before the page boundary. The
        // remaining three dwords straddle it at every possible split.
        for (unsigned before : {5u, 3u, 2u, 1u}) {
            trace = {edge - before};
            backing.fill(0xa5);
            auto expected = backing;
            for (unsigned i = 0; i < 4; ++i) {
                auto index = (i < before ? 4096 : 8192) + i - before;
                backing[index] = uint8_t(0x44332211u >> (8 * i));
                expected[index] = uint8_t(0x78654321u >> (8 * i));
            }
            auto original = backing;
            uint64_t rax = UINT64_MAX;
            check(uc_reg_write(uc, UC_X86_REG_RDI, &trace.address) == UC_ERR_OK &&
                  uc_reg_write(uc, UC_X86_REG_RAX, &rax) == UC_ERR_OK &&
                  uc_ctl_flush_tlb(uc) == UC_ERR_OK &&
                  uc_emu_start(uc, code, code + 2, 0, 0) == UC_ERR_OK &&
                  uc_reg_read(uc, UC_X86_REG_RAX, &rax) == UC_ERR_OK &&
                  rax == 0x44332211 && backing == original, "unaligned refill read");
            rax = 0x78654321;
            check(uc_reg_write(uc, UC_X86_REG_RAX, &rax) == UC_ERR_OK &&
                  uc_ctl_flush_tlb(uc) == UC_ERR_OK &&
                  uc_emu_start(uc, code + 4, code + 6, 0, 0) == UC_ERR_OK &&
                  backing == expected, "unaligned refill write");
            check(!trace.wrong && trace.count == (hooked ? 3u : 0u), "unaligned hook trace");
        }
    }
    check(uc_hook_del(uc, hook) == UC_ERR_OK && uc_close(uc) == UC_ERR_OK,
          "close unaligned engine");
}

// The adapter only exposes R/RW transitions. Exercise read revocation
// directly on the same checked engine and translated load.
void revoke_read(unsigned perms) {
    // Use a different TLB index from code so the exit fetch cannot evict the load.
    constexpr auto data_page = base + 4096;
    uc_x86_checked_guard guard{};
    guard.eligible = [](const uint8_t*, size_t) { return false; };
    uc_engine* uc{};
    check(uc_open(UC_ARCH_X86, UC_MODE_64, &uc) == UC_ERR_OK, "open engine");
    check(uc_x86_set_checked_guard_v3(uc, &guard) == UC_ERR_OK, "checked guard");
    check(uc_mem_map(uc, code, 4096, UC_PROT_READ | UC_PROT_EXEC) == UC_ERR_OK &&
          uc_mem_map(uc, data_page, 4096, perms) == UC_ERR_OK, "map checked pages");
    constexpr uint8_t load[]{0x8b, 0x07, 0x8b, 0x07}; // mov eax,[rdi] twice
    check(uc_mem_write(uc, code, load, sizeof(load)) == UC_ERR_OK &&
          uc_reg_write(uc, UC_X86_REG_RDI, &data_page) == UC_ERR_OK, "prepare load");
    const auto run_load = [&] { return uc_emu_start(uc, code, code + sizeof(load), 0, 0); };
    check(run_load() == UC_ERR_OK, "warm read translation");
    check(uc_mem_protect(uc, data_page, 4096, perms & ~UC_PROT_READ) == UC_ERR_OK, "revoke read");
    check(run_load() == UC_ERR_READ_PROT, "stale readable TLB entry");
    check(uc_close(uc) == UC_ERR_OK, "close engine");
}
#endif

void checked_read_only() {
    auto cpu = unicorn();
    enable_native_instruction_guard(*cpu);
    cpu->map(code, page, 5);
    // mov eax, [rdi]; add eax, [rdi]; int3; mov [rdi], eax; int3
    cpu->write(code, std::array<uint8_t, 8>{0x8b, 0x07, 0x03, 0x07, 0xcc, 0x89, 0x07, 0xcc});
    cpu->map(base, page, 6);
    const auto at = base + page - 5;
    cpu->write(at, std::array<uint8_t, 4>{7, 0, 0, 0});
    cpu->protect_data(base, page, 4);
    const auto load = run(*cpu, code, at);
    check(load.reason == Reason::service && load.state.rax == 14, "repeated read-only load");
    const auto denied = run(*cpu, code + 5, at);
    check(denied.reason == Reason::fault && denied.detail == "write_protected" &&
          denied.fault_address == at, "warm read-only page writable");
    const auto cross = run(*cpu, code, base + page - 2);
    check(cross.reason == Reason::fault && cross.detail == "read_unmapped",
          "read-only page crossing missed fault");
    cpu->protect_data(base, page, 6);
    cpu->write(at, std::array<uint8_t, 4>{9, 0, 0, 0});
    cpu->protect_data(base, page, 4);
    const auto again = run(*cpu, code, at);
    check(again.reason == Reason::service && again.state.rax == 18, "stale read-only translation");
    const auto text = run(*cpu, code, code);
    check(text.reason == Reason::service && text.state.rax == 0x0e060f16, "read executable text");
}

void gpu_dependencies() {
    auto cpu = unicorn();
    cpu->map(code, page, 5);
    // movzx eax, byte ptr [rdi]; int3; mov byte ptr [rdi], 42; int3
    cpu->write(code, std::array<uint8_t, 11>{0x0f, 0xb6, 0x07, 0xcc, 0xc6, 0x07, 0x2a, 0xcc,
                                             0x8b, 0x07, 0xcc}); // mov eax, [rdi]; int3
    cpu->map(base, 4 * page, 6);
    cpu->protect_data(base, 2 * page, 6);
    cpu->protect_data(base + 2 * page, page, 4);
    auto& memory = cpu->memory();
    constexpr auto target = base + page;
    constexpr std::array ranges{GpuWriteRange{target, page}};
    const auto owner = std::this_thread::get_id();
    unsigned retired = 0;
    const auto publish = [&] {
        check(std::this_thread::get_id() == owner, "GPU retirement off guest thread");
        ++retired;
        cpu->write(target, std::array<uint8_t, 1>{uint8_t(10 + retired)});
    };
    const auto arm = [&] {
        const auto before = retired;
        check(cpu->defer_gpu_writes(ranges, publish) && retired == before, "eager GPU retirement");
    };
    std::array<uint8_t, 1> value{};
    cpu->write(base, std::array<uint8_t, 1>{9});
    arm();
    const auto independent = run(*cpu, code, base);
    check(independent.reason == Reason::service && independent.state.rax == 9 && !retired,
          "unrelated guest load waited");
    check(memory.read(base, value) == CopyResult::ok && value[0] == 9 && !retired,
          "unrelated host load waited");
    const auto dependent = run(*cpu, code, target);
    check(dependent.reason == Reason::service && dependent.state.rax == 11 && retired == 1,
          "guest load missed GPU write");
    arm();
    check(run(*cpu, code + 4, target).reason == Reason::service && retired == 2,
          "guest store did not retire GPU write");
    check(memory.read(target, value) == CopyResult::ok && value[0] == 42, "guest store overwritten");
    arm();
    check(memory.read(target, value) == CopyResult::ok && value[0] == 13 && retired == 3,
          "host load missed GPU write");
    arm();
    check(memory.write(target, std::array<uint8_t, 1>{77}) == CopyResult::ok && retired == 4 &&
          memory.read(target, value) == CopyResult::ok && value[0] == 77, "host store overwritten");
    arm();
    cpu->finish_gpu_writes();
    cpu->finish_gpu_writes();
    check(retired == 5 && memory.read(target, value) == CopyResult::ok && value[0] == 15,
          "explicit drain was not exactly once");

    // Unsorted, nested and touching writes form two islands. An interior
    // hole must stay accessible, including its last byte.
    constexpr std::array islands{GpuWriteRange{base + 160, 16}, GpuWriteRange{base + 100, 32},
                                 GpuWriteRange{base + 104, 2}, GpuWriteRange{base + 132, 4},
                                 GpuWriteRange{base + 126, 8}, GpuWriteRange{base + 100, 32}};
    unsigned drains = 0;
    for (auto at : {base + 100, base + 131, base + 135, base + 160, base + 175}) {
        const auto prior = drains;
        check(cpu->defer_gpu_writes(islands, [&] { ++drains; }), "index setup");
        for (auto gap : {base + 99, base + 136, base + 159, base + 176})
            check(memory.read(gap, value) == CopyResult::ok && drains == prior, "gap fenced");
        check(memory.read(at, value) == CopyResult::ok && drains == prior + 1, "write missed");
    }
    check(cpu->defer_gpu_writes(islands, [&] { ++drains; }), "crossing setup");
    std::array<uint8_t, 2> crossing{};
    check(memory.read(base + 159, crossing) == CopyResult::ok && drains == 6, "crossing missed");

    // Read-only GPU page, CPU-only page, unmapped page and wrapping interval.
    for (auto invalid : {base + 2 * page, base + 3 * page, base + 4 * page, UINT64_MAX - page + 1}) {
        const std::array mixed{ranges.front(), GpuWriteRange{invalid, page}};
        check(!cpu->defer_gpu_writes(mixed, publish), "invalid GPU destination accepted");
        const auto read = run(*cpu, code, target);
        cpu->finish_gpu_writes();
        check(read.reason == Reason::service && read.state.rax == 15 && retired == 5,
              "invalid GPU range installed a partial dependency");
    }
    arm();
    cpu->protect_data(target, page, 4);
    check(retired == 6 && memory.read(target, value) == CopyResult::ok && value[0] == 16 &&
          memory.write(target, value) == CopyResult::protected_access,
          "protection change failed to drain pending GPU writes");

    // Reuse the compiled load across a fence expansion and cross the first
    // byte of the dependency with the final byte of an unaligned dword.
    constexpr std::array narrow{GpuWriteRange{base + 128, 1}};
    check(run(*cpu, code + 8, base + 125).state.rax == 0, "initial dword");
    check(cpu->defer_gpu_writes(narrow, [&] {
        cpu->write(base + 128, std::array<uint8_t, 1>{0x41});
    }), "expanding hook");
    check(!cpu->defer_gpu_writes(narrow, [] {}), "overwriting pending work");
    check(run(*cpu, code + 8, base + 125).state.rax == 0x41000000, "crossing load missed write");

    // Exact guest ticket polls can see one submitted frame ahead. Restore
    // the actual counter before committing the output, then publish for real.
    constexpr auto label = base + 256;
    constexpr std::array frame{GpuWriteRange{label, 8, 2}, narrow.front()};
    cpu->write(code + 32, std::array<uint8_t, 4>{0x48, 0x8b, 0x07, 0xcc});
    unsigned joins = 0;
    auto commit = [&] {
        ++joins;
        check(memory.read(label, value) == CopyResult::ok && value[0] == 0, "ticket leaked into retirement");
        cpu->write(base + 128, std::array<uint8_t, 1>{77});
        cpu->write(label, std::array<uint8_t, 1>{2});
    };
    check(cpu->defer_gpu_writes(frame, commit), "frame ticket declined");
    for (int i = 0; i < 2; ++i)
        check(run(*cpu, code + 32, label).state.rax == 2 && !joins, "ticket poll stalled");
    check(run(*cpu, code, base + 128).state.rax == 77 && joins == 1, "dependent data read ran ahead");
    for (unsigned kind = 0; kind < 4; ++kind) {
        cpu->write(label, std::array<uint8_t, 1>{0});
        check(cpu->defer_gpu_writes(frame, commit), "ticket rearm failed");
        if (!kind) check(run(*cpu, code, label).state.rax == 2, "partial read");
        if (kind == 1) check(memory.read(label, value) == CopyResult::ok && value[0] == 2, "host read");
        if (kind == 2) check(run(*cpu, code + 4, label).reason == Reason::service, "ticket store");
        if (kind == 3) cpu->finish_gpu_writes();
        check(joins == kind + 2, "ticket access skipped retirement");
    }
    check(!cpu->defer_gpu_writes(std::array{frame.front(), GpuWriteRange{label+7, 1}}, commit) &&
          !cpu->defer_gpu_writes(std::array{GpuWriteRange{label+1, 8, 2}}, commit) &&
          !cpu->defer_gpu_writes(std::array{frame.front(), GpuWriteRange{label+8, 8, 3}}, commit),
          "invalid ticket fence accepted");

    // mov qword [rdi], 99; int3
    cpu->write(code + 64, std::array<uint8_t, 8>{0x48, 0xc7, 0x07, 99, 0, 0, 0, 0xcc});
    for (bool poll : {false, true}) {
        cpu->write(label, std::array<uint8_t, 1>{0});
        const auto before = joins;
        check(cpu->defer_gpu_writes(frame, commit), "counter acknowledgement setup");
        if (poll) check(run(*cpu, code + 32, label).state.rax == 2, "counter poll");
        check(run(*cpu, code + 64, label).reason == Reason::service &&
              joins == before + unsigned(!poll), "acknowledgement order");
        check(run(*cpu, code + 32, label).state.rax == 99, "lost acknowledgement");
        cpu->finish_gpu_writes();
        check(joins == before + 1 && run(*cpu, code + 32, label).state.rax == 99,
              "late GPU counter overwrote acknowledgement");
    }

    unsigned attempts = 0;
    check(cpu->defer_gpu_writes(narrow, [&] {
        ++attempts;
        throw std::runtime_error("renderer_failed");
    }), "failure fence");
    for (unsigned i = 0; i != 2; ++i) {
        try {
            run(*cpu, code, base + 128);
            throw std::runtime_error("failed GPU completion allowed execution");
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "renderer_failed", "lost GPU failure");
        }
    }
    check(attempts == 1, "failed GPU write retried");
}

void invalid_ranges() {
    auto cpu = unicorn();
    cpu->map(base, page, 6);
    for (unsigned flags : {0, 1, 2, 3, 5, 7, 8}) reject(*cpu, base, page, flags);
    reject(*cpu, base, 0, 4);
    reject(*cpu, base + 4096, page, 4);
    reject(*cpu, base, page - 4096, 4);
    reject(*cpu, UINT64_MAX - page + 1, page, 4);
    reject(*cpu, base, 2 * page, 4); // missing suffix
    cpu->map(base + page, page, 5);
    reject(*cpu, base, 2 * page, 4);
    reject(*cpu, base + page, page, 6);
    auto& memory = cpu->memory();
    constexpr std::array<uint8_t, 1> marker{1};
    check(!cpu->gpu_readable(base, 1) && !cpu->gpu_readable(base + page, 1) &&
          memory.write(base, marker) == CopyResult::ok &&
          memory.write(base + page, marker) == CopyResult::protected_access, "rejected range changed state");

    constexpr auto split = base + 3 * page;
    cpu->map(split, 4096, 6);
    cpu->map(split + 4096, page - 4096, 4);
    cpu->map_tail(split + page, 512);
    reject(*cpu, split, 2 * page, 4);
    check(!cpu->gpu_readable(split, 1) && !cpu->gpu_readable(split + page, 512) &&
          memory.write(split, marker) == CopyResult::ok, "partial page granted access");
    cpu->protect_data(split, page, 6);
    check(cpu->gpu_readable(split, page) && memory.write(split + 4096, marker) == CopyResult::ok,
          "adjacent data pages");
    reject(*cpu, split, 2 * page, 4);
    check(cpu->gpu_readable(split, page) && memory.write(split, marker) == CopyResult::ok,
          "failed update removed earlier permission");
    check(!cpu->began_execution(), "unexpected guest execution");
}
}

int main() try {
    transitions();
    checked_read_only();
#ifdef PS5_TEST_RO_TLB
    refill_transitions();
    unaligned_refills(false);
    unaligned_refills(true);
    revoke_read(UC_PROT_READ);
    revoke_read(UC_PROT_READ | UC_PROT_EXEC);
#endif
    invalid_ranges();
    gpu_dependencies();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
