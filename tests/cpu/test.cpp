#include "ps5/cpu.hpp"
#include <array>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <thread>

using namespace ps5::cpu;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

static void expect(bool pass, const char* error) {
    if (!pass) throw std::runtime_error(error);
}

static constexpr uint64_t code = 0x400000;

static void smoke() {
    auto cpu = unicorn();
    cpu->map(code, 4096, 5);
    constexpr uint8_t program[] = {
        0x90, 0xcc, 0x4c, 0x89, 0xd8, 0x90, // nop, int3, mov r11 to rax, nop
        0x0f, 0x05,                         // syscall
        0x0f, 0x34,                         // sysenter
        0xcd, 0x80,                         // int 0x80
        0x0f, 0x0b,                         // ud2
        0xeb, 0xfe                          // spin
    };
    cpu->write(code, program);
    auto limit = Clock::now() + 1s;
    auto id = cpu->create({code});
    auto result = cpu->run(id, 0, limit);
    expect(result.reason == Reason::budget && result.state.rip == code, "zero_budget");
    expect(!cpu->began_execution(), "zero_budget_execution");
    result = cpu->run(id, 1, limit);
    expect(cpu->began_execution(), "missing_execution");
    expect(result.reason == Reason::budget && result.state.rip == code + 1, "one_instruction");
    result = cpu->run(id, 1, limit);
    expect(result.reason == Reason::service && result.trap_pc == code + 1 &&
           result.state.rip == code + 2, "service");
    cpu->set_r11(id, 42);
    result = cpu->run(id, 5, limit, code + 5);
    expect(result.reason == Reason::stopped && result.state.rax == 42, "service_return");

    for (auto offset : {6, 8, 10, 12}) {
        auto thread = cpu->create({code + offset});
        result = cpu->run(thread, 16, limit);
        expect(result.reason == Reason::fault, "fault_or_mediation");
        if (offset != 12) expect(result.trap_pc == code + offset, "rejected_trap_pc");
        if (offset == 6 || offset == 8) expect(result.detail == "unsupported_syscall", "syscall");
        if (offset == 10) expect(result.detail == "unsupported_interrupt", "interrupt");
        if (offset == 12) expect(result.detail == "invalid_instruction" &&
                                 result.state.rip == code + offset, "invalid_opcode");
    }
    auto spin = cpu->create({code + 14});
    result = cpu->run(spin, UINT64_MAX, Clock::now() + 2ms);
    expect(result.reason == Reason::cancelled && result.detail == "deadline", "deadline");
}

static void permissions() {
    constexpr uint64_t target = code + 4096;
    constexpr uint8_t operations[] = {
        0x48, 0x8b, 0x07, 0xcc, // read [rdi], int3
        0x48, 0x89, 0x07, 0xcc, // write [rdi], int3
    };
    constexpr uint8_t execute[] = {0x90, 0xcc}; // nop, int3
    auto probe = [&](uint64_t pc, unsigned flags) {
        auto cpu = unicorn();
        cpu->map(code, 4096, 5);
        cpu->write(code, operations);
        if (flags) {
            cpu->map(target, 4096, flags);
            cpu->write(target, execute);
        }
        auto thread = cpu->create({.rip = pc, .rdi = target});
        return cpu->run(thread, 4, Clock::now() + 1s);
    };
    auto check = [&](uint64_t pc, unsigned flags, unsigned relaxed, const char* detail) {
        auto fault = probe(pc, flags);
        expect(fault.reason == Reason::fault && fault.state.rip == pc &&
               fault.fault_address == target && fault.detail == detail, detail);
        auto sentinel = probe(pc, relaxed);
        expect(sentinel.reason == Reason::service && sentinel.detail == "int3" &&
               sentinel.state.rip == pc + (pc == target ? 2 : 4), "permission_control");
    };
    check(code, 0, 4, "read_unmapped");
    check(code + 4, 0, 6, "write_unmapped");
    check(target, 0, 5, "execute_unmapped");
    check(code, 2, 6, "read_protected");
    check(code + 4, 4, 6, "write_protected");
    check(target, 4, 5, "execute_protected");
}

static void isolation() {
    // The numeric address of a live host word confers no access. Even a
    // guest page mapped at that address must have independent storage.
    constexpr uint64_t sentinel = 0x1020304050607080;
    volatile uint64_t host = sentinel;
    const auto address = reinterpret_cast<uintptr_t>(&host);
    const auto page = address & ~uint64_t{4095};
    constexpr uint8_t program[] = {
        0x48, 0x8b, 0x07, 0xcc, // mov rax, [rdi]; int3
        0x48, 0x89, 0x07, 0xcc, // mov [rdi], rax; int3
    };
    auto cpu = unicorn();
    cpu->map(code, 4096, 5);
    cpu->write(code, program);
    auto access = [&](uint64_t pc) {
        auto id = cpu->create({.rip = pc, .rax = 42, .rdi = address});
        return cpu->run(id, 4, Clock::now() + 1s);
    };
    for (auto pc : {code, code + 4}) {
        auto fault = access(pc);
        expect(fault.reason == Reason::fault && fault.state.rip == pc &&
               fault.fault_address == address && host == sentinel, "host_address_access");
    }
    cpu->map(page, 4096, 6);
    auto first = access(code);
    expect(first.reason == Reason::service && !first.fault_address && first.state.rax == 0,
           "guest_initial_storage");
    expect(access(code + 4).reason == Reason::service && host == sentinel, "host_word_changed");
    auto loaded = access(code);
    expect(loaded.reason == Reason::service && loaded.state.rax == 42, "guest_storage");
    cpu->cancel();
    cpu.reset();

    cpu = unicorn();
    auto fresh = access(code);
    expect(fresh.reason == Reason::fault && fresh.detail == "execute_unmapped" &&
           fresh.fault_address == code, "stale_code_or_cancellation");
    cpu->map(page, 4096, 6);
    std::array<uint8_t, 8> bytes{};
    cpu->read(address, bytes);
    expect(bytes == std::array<uint8_t, 8>{} && host == sentinel, "stale_guest_storage");
}

static void service_memory() {
    auto cpu = unicorn();
    auto& memory = cpu->memory();
    constexpr uint64_t page = 4096, boundary = code + page;
    constexpr std::array<uint8_t, 4> source{1, 2, 3, 4};
    constexpr std::array<uint8_t, 4> sentinel{5, 6, 7, 8};
    auto output = sentinel;
    expect(memory.read(UINT64_MAX, {}) == CopyResult::ok &&
           memory.write(UINT64_MAX, {}) == CopyResult::ok, "empty_copy");
    expect(memory.read(UINT64_MAX - 2, output) == CopyResult::overflow && output == sentinel &&
           memory.write(UINT64_MAX - 2, source) == CopyResult::overflow, "copy_overflow");

    cpu->map(code, page, 6);
    cpu->map(boundary + page, page, 6);
    cpu->write(boundary - 2, std::span(sentinel).first(2));
    output = source;
    expect(memory.read(boundary - 2, output) == CopyResult::unmapped && output == source,
           "partial_gap_read");
    expect(memory.write(boundary - 2, source) == CopyResult::unmapped, "gap_write");
    cpu->map(boundary, page, 4);
    cpu->write(boundary, std::span(sentinel).last(2));
    expect(memory.write(boundary - 2, source) == CopyResult::protected_access, "protected_write");
    output.fill(0);
    expect(memory.read(boundary - 2, output) == CopyResult::ok && output == sentinel,
           "partial_guest_write");

    constexpr uint64_t next = boundary + 2 * page;
    cpu->map(next, page, 2);
    expect(memory.write(next - 2, source) == CopyResult::ok, "cross_page_write");
    expect(memory.read(next - 2, output) == CopyResult::protected_access && output == sentinel,
           "partial_protected_read");
    cpu->read(next - 2, output);
    expect(output == source, "cross_page_bytes");
}

static double interrupt_loop() {
    auto cpu = unicorn();
    cpu->map(code, 4096, 5);
    constexpr uint8_t program[] = {0x48, 0xff, 0xc0, 0xeb, 0xfb}; // inc rax; jmp -5
    cpu->write(code, program);
    unsigned ids[] = {cpu->create({code}), cpu->create({code})};
    auto limit = Clock::now() + 2s;
    // Both contexts must have resumed and incremented before cancellation is armed.
    for (unsigned round : {1u, 2u}) {
        for (auto id : ids) {
            auto result = cpu->run(id, 2000, limit);
            expect(result.reason == Reason::budget && result.state.rax == 1000 * round, "spin_not_started");
        }
    }
    Clock::time_point request;
    std::jthread timer([&] {
        std::this_thread::sleep_for(2ms);
        request = Clock::now();
        cpu->cancel();
    });
    unsigned i = 0;
    for (;;) {
        auto result = cpu->run(ids[i], 16384, limit);
        i ^= 1;
        if (result.reason == Reason::budget) continue;
        expect(result.reason == Reason::cancelled && result.detail == "cancelled", "loop_not_cancelled");
        auto other = cpu->run(ids[i], 16384, limit);
        expect(other.reason == Reason::cancelled && other.detail == "cancelled", "peer_not_cancelled");
        break;
    }
    auto end = Clock::now();
    timer.join();
    expect(end - request <= 100ms, "cancellation_latency");
    return std::chrono::duration<double, std::milli>(end - request).count();
}

int main() try {
    smoke();
    permissions();
    isolation();
    service_memory();
    printf("{\"contexts_started\":2,\"cancellation_ms\":%.6f}\n", interrupt_loop());
}
catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
