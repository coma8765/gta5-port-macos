#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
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

static void scoped_timestamps(Engine& cpu) {
    uint64_t ticks = 0x87654321ffffffffull;
    auto sample = +[](void* p) { return (*static_cast<uint64_t*>(p))++; };
    set_scoped_tsc(cpu, &ticks, sample);
    cpu.map(code, 4096, 5);
    cpu.write(code, std::array<uint8_t,7>{0x0f,0x31,0xcc,0x0f,0x01,0xf9,0xcc});
    auto read = [&](bool serial) {
        auto id = cpu.create({.rip=code + (serial ? 3 : 0), .rax=UINT64_MAX,
                              .rdx=UINT64_MAX, .rcx=UINT64_MAX});
        auto out = cpu.run(id, 4, Clock::now() + 1s);
        expect(out.reason == Reason::service && out.trap_pc == code + (serial ? 6 : 2),
               "timestamp retirement");
        expect(out.state.rcx == (serial ? 0 : UINT64_MAX), "timestamp auxiliary register");
        expect(!(out.state.rax >> 32) && !(out.state.rdx >> 32), "timestamp zero extension");
        return (out.state.rdx << 32) | out.state.rax;
    };
    for (bool serial : {false, true, false, true}) {
        const auto before = ticks;
        expect(read(serial) == before && ticks == before + 1, "shared instruction clock");
    }
    set_scoped_tsc(cpu, nullptr, nullptr);
    const auto before = ticks;
    read(false);
    read(true);
    expect(ticks == before, "timestamp reader release");
}

static void clzero(Engine& cpu) {
    constexpr uint64_t data = 0x100191000, page = 4096, ro = data + page;
    cpu.map(code, page, 5);
    cpu.map(data, page, 6);
    cpu.map(ro, page, 4);
    constexpr auto low = uint32_t(data);
    cpu.map(low, page, 6);
    constexpr uint8_t clear[]{
        0x0f, 0x01, 0xfc, 0xcc,  // clzero; int3
        0xf9, 0x9c, 0x41, 0x58,  // stc; pushfq; pop r8
        0x0f, 0x01, 0xfc,
        0x9c, 0x41, 0x59, 0xcc   // pushfq; pop r9; int3
    };
    constexpr uint8_t loop[]{
        0x0f, 0x01, 0xfc, 0x48, 0x83, 0xc0, 0x40, // clzero; add rax,64
        0x48, 0xff, 0xc9, 0x75, 0xf4, 0xcc        // dec rcx; jnz loop; int3
    };
    cpu.write(code, clear);
    cpu.write(code + 32, std::array<uint8_t, 10>{
        0x67, 0x0f, 0x01, 0xfc, 0xcc, 0xf0, 0x0f, 0x01, 0xfc, 0xcc});
    cpu.write(code + 64, loop);
    // CLWB [RDI] and CLFLUSH [RDI + RCX*2]. Each must validate the
    // addressed byte, even when Unicorn would retire it as a no-op.
    cpu.write(code + 96, std::array<uint8_t, 9>{
        0x66, 0x0f, 0xae, 0x37, 0x0f, 0xae, 0x3c, 0x4f, 0xcc});
    std::array<uint8_t, page> dirty, after{};
    dirty.fill(0xa5);
    cpu.write(ro, dirty);
    cpu.write(low, dirty);
    cpu.write(data, dirty);
    const auto address32 = cpu.create({.rip=code + 32, .rax=data + 1});
    const auto narrow = cpu.run(address32, 3, Clock::now() + 1s);
    cpu.read(low, after);
    auto low_result = dirty;
    std::fill_n(low_result.begin(), 64, 0);
    expect(narrow.reason == Reason::service && narrow.state.rax == data + 1 &&
           after == low_result, "clzero_address32");
    const auto locked = cpu.create({.rip=code + 37, .rax=data});
    const auto invalid = cpu.run(locked, 3, Clock::now() + 1s);
    cpu.read(data, after);
    expect(invalid.reason == Reason::fault && invalid.detail == "invalid_instruction" &&
           invalid.state.rip == code + 37 && after == dirty, "clzero_lock");
    for (auto offset : {0u, 65u, 127u, 4095u}) {
        cpu.write(data, dirty);
        const auto id = cpu.create({.rip=code, .rax=data + offset, .rdi=42});
        const auto step = cpu.run(id, 1, Clock::now() + 1s);
        expect(step.reason == Reason::budget && step.state.rip == code + 3 &&
               step.state.rax == data + offset && step.state.rdi == 42, "clzero_step");
        cpu.read(data, after);
        auto expected = dirty;
        std::fill_n(expected.begin() + (offset & ~63u), 64, 0);
        expect(after == expected, "clzero_line_extent");
    }
    const auto flags = cpu.create({.rip=code + 4, .rsp=ro, .rax=data, .rcx=17});
    const auto saved = cpu.run(flags, 16, Clock::now() + 1s);
    expect(saved.reason == Reason::service && saved.state.r8 == saved.state.r9 &&
           (saved.state.r9 & 1) && saved.state.rcx == 17 && saved.state.rax == data, "clzero_flags");
    for (auto at : {ro, ro + page}) {
        const auto id = cpu.create({.rip=code, .rax=at + 63});
        const auto fault = cpu.run(id, 2, Clock::now() + 1s);
        expect(fault.reason == Reason::fault && fault.state.rip == code && fault.fault_address == at &&
               fault.detail == (at == ro ? "write_protected" : "write_unmapped"), "clzero_fault");
    }
    cpu.read(ro, after);
    expect(after == dirty, "clzero_protection");
    for (auto at : {ro + page - 3, ro + page - 2, ro + page}) {
        const auto id = cpu.create({.rip=code + 96, .rdi=at, .rcx=1});
        const auto step = cpu.run(id, 3, Clock::now() + 1s);
        if (at + 2 < ro + page) expect(step.reason == Reason::service, "cache_read_only");
        else expect(step.reason == Reason::fault && step.fault_address == ro + page &&
                    step.detail == "read_unmapped" && step.state.rip == code + (at == ro + page ? 96 : 100),
                    "cache_maintenance_fault");
    }
    cpu.read(ro, after);
    expect(after == dirty, "cache_maintenance_wrote_memory");
    cpu.write(data, dirty);
    const auto repeat = cpu.create({.rip=code + 64, .rax=data, .rcx=page / 64});
    const auto done = cpu.run(repeat, 4 * (page / 64) + 1, Clock::now() + 1s);
    cpu.read(data, after);
    expect(done.reason == Reason::service && done.state.rax == ro && !done.state.rcx &&
           after == decltype(after){}, "clzero_loop");
}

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

    // Exercise both RCX initialization and capture of a guest-modified value.
    cpu->write(code + 32, std::array<uint8_t, 4>{0x48, 0xff, 0xc1, 0xcc}); // inc rcx, int3
    auto fourth = cpu->create({.rip = code + 32, .rcx = 0x100000000ull});
    result = cpu->run(fourth, 4, limit);
    expect(result.reason == Reason::service && result.trap_pc == code + 35 &&
           result.state.rcx == 0x100000001ull, "fourth_argument_rcx");

    // Preserve the full fifth and sixth SysV arguments across a service
    // return, including a context switch to a clean guest thread.
    cpu->write(code + 40, std::array<uint8_t, 8>{
        0x49, 0xff, 0xc0, 0x49, 0xff, 0xc9, 0xcc, 0xcc}); // inc r8, dec r9, int3, int3
    auto args = cpu->create({.rip = code + 40, .r8 = 0x100000000ull, .r9 = 0x300000000ull});
    result = cpu->run(args, 4, limit);
    expect(result.reason == Reason::service && result.trap_pc == code + 46 &&
           result.state.r8 == 0x100000001ull && result.state.r9 == 0x2ffffffffull, "argument_capture");
    auto clean = cpu->create({code});
    result = cpu->run(clean, 4, limit);
    expect(result.reason == Reason::service && !result.state.r8 && !result.state.r9, "argument_isolation");
    cpu->set_rax(args, 42);
    result = cpu->run(args, 4, limit);
    expect(result.reason == Reason::service && result.trap_pc == code + 47 && result.state.rax == 42 &&
           result.state.r8 == 0x100000001ull && result.state.r9 == 0x2ffffffffull, "argument_resume");

    // Reuse a cached block with a different stop in its interior.
    auto warm = cpu->create({code});
    expect(cpu->run(warm, 4, limit).reason == Reason::service, "warm_service");
    auto replay = cpu->create({code});
    result = cpu->run(replay, 4, limit, code + 1);
    expect(result.reason == Reason::stopped && result.state.rip == code + 1, "cached_stop");
    expect(cpu->run(replay, 4, limit).reason == Reason::service, "resume_cached_stop");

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

static void vectors() {
    auto cpu = unicorn();
    constexpr uint64_t data = code + 4096;
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    constexpr uint8_t program[] = {
        0xc5, 0xfa, 0x10, 0x00,               // vmovss (%rax), %xmm0
        0xc5, 0xfa, 0x10, 0x48, 0x04,         // vmovss 0x4(%rax), %xmm1
        0xc5, 0xfa, 0x5e, 0xc9,               // vdivss %xmm1, %xmm0, %xmm1
        0xc5, 0xfa, 0x11, 0x48, 0x10,         // vmovss %xmm1, 0x10(%rax)
        0xc5, 0xfa, 0x58, 0xc1,               // vaddss %xmm1, %xmm0, %xmm0
        0xc5, 0xfa, 0x11, 0x40, 0x14,         // vmovss %xmm0, 0x14(%rax)
        0xc5, 0xfa, 0x2a, 0x40, 0x08,         // vcvtsi2ssl 0x8(%rax), %xmm0, %xmm0
        0xc5, 0xfa, 0x11, 0x40, 0x18,         // vmovss %xmm0, 0x18(%rax)
        0xc5, 0xfa, 0x2c, 0x50, 0x0c,         // vcvttss2si 0xc(%rax), %edx
        0xc5, 0xf8, 0x28, 0xc8,               // vmovaps %xmm0, %xmm1
        0xc5, 0xe8, 0x57, 0xd2,               // vxorps %xmm2, %xmm2, %xmm2
        0xc4, 0xe3, 0x79, 0x21, 0xc1, 0x10,   // vinsertps $0x10, %xmm1, %xmm0, %xmm0
        0xc4, 0xe3, 0x79, 0x21, 0xc1, 0x20,   // vinsertps $0x20, %xmm1, %xmm0, %xmm0
        0xc4, 0xe3, 0x79, 0x21, 0xc1, 0x30,   // vinsertps $0x30, %xmm1, %xmm0, %xmm0
        0xc5, 0xf8, 0x29, 0x40, 0x20,         // vmovaps %xmm0, 0x20(%rax)
        0xc5, 0xf8, 0x58, 0x00,               // vaddps (%rax), %xmm0, %xmm0
        0xc5, 0xf8, 0x11, 0x40, 0x30,         // vmovups %xmm0, 0x30(%rax)
        0xc5, 0xfa, 0x6f, 0x40, 0x40,         // vmovdqu 0x40(%rax), %xmm0
        0xc5, 0xf8, 0x5b, 0xc0,               // vcvtdq2ps %xmm0, %xmm0
        0xc5, 0xfa, 0x7f, 0x40, 0x50,         // vmovdqu %xmm0, 0x50(%rax)
        0xc5, 0xf9, 0x5b, 0xc0,               // vcvtps2dq %xmm0, %xmm0
        0xc5, 0xfa, 0x7f, 0x40, 0x60,         // vmovdqu %xmm0, 0x60(%rax)
        0xcc,                                 // int3
    };
    cpu->write(code, program);
    using Words = std::array<uint32_t, 28>;
    using Bytes = std::array<uint8_t, sizeof(Words)>;
    auto bits = [](float f) { return std::bit_cast<uint32_t>(f); };
    Words input{bits(7.5f), bits(2.5f), 4, bits(-5.75f)};
    input[16] = 1;
    input[17] = uint32_t(-2);
    input[18] = 3;
    input[19] = 42;
    cpu->write(data, std::bit_cast<Bytes>(input));
    auto thread = cpu->create({.rip = code, .rax = data});
    auto limit = Clock::now() + 1s;
    auto result = cpu->run(thread, 3, limit);
    expect(result.reason == Reason::budget && result.state.rip == code + 13 &&
           cpu->scalar_args(thread) == std::array{7.5f, 3.0f}, "vdivss_source_or_budget");
    result = cpu->run(thread, 128, limit);
    expect(result.reason == Reason::service && result.state.rdx == uint32_t(-5), "vcvttss2si");
    Bytes bytes{};
    cpu->read(data, bytes);
    auto out = std::bit_cast<Words>(bytes);
    expect(out[4] == bits(3) && out[5] == bits(10.5f) && out[6] == bits(4), "vex_scalar");
    for (unsigned lane = 0; lane != 4; ++lane) {
        expect(out[8 + lane] == bits(4) &&
               out[12 + lane] == bits(4 + std::bit_cast<float>(input[lane])), "vex_pack");
        expect(out[20 + lane] == bits(float(std::bit_cast<int32_t>(input[16 + lane]))) &&
               out[24 + lane] == input[16 + lane], "vex_conversion");
    }
    // A service result updates just the selected saved context and low lane.
    auto peer = cpu->create({.rip = code, .rax = data, .rdx = 81});
    result = cpu->run(peer, 2, limit);
    expect(result.reason == Reason::budget && result.state.rdx == 81, "rdx_context");
    cpu->set_rax(peer, 123);
    cpu->set_scalar_result(peer, 5.0f);
    expect(cpu->scalar_args(peer) == std::array{5.0f, 2.5f} &&
           cpu->scalar_args(thread)[1] == 4.0f, "scalar_saved_context");
    result = cpu->run(peer, 1, limit);
    expect(result.reason == Reason::budget && result.state.rax == 123 &&
           cpu->scalar_args(peer) == std::array{5.0f, 2.0f}, "scalar_resume");
    auto unsupported = cpu->create({.rip = code + 9});
    result = cpu->run(unsupported, 1, limit);
    expect(result.reason == Reason::fault && result.detail == "unsupported_vdivss" &&
           result.state.rip == code + 9, "unqualified_division");
}

static void partial_page(uint64_t size, bool guarded) {
    constexpr uint64_t base = code + 4096;
    const auto end = base + size;
    auto cpu = unicorn();
    cpu->map(code, 4096, 5);
    cpu->map_tail(base, size);
    if (guarded) enable_native_instruction_guard(*cpu);
    constexpr uint8_t program[] = {
        0x48, 0x89, 0x07, 0xcc, // mov [rdi],rax
        0x48, 0x8b, 0x07, 0xcc, // mov rax,[rdi]
        0xc5, 0xf8, 0x11, 0x07, 0xcc, // vmovups [rdi],xmm0
        0x48, 0x89, 0x07, // mov [rdi],rax
        0x48, 0x89, 0x47, 0x04, // mov [rdi+4],rax
        0xff, 0xd0, // call rax
    };
    cpu->write(code, program);
    auto& mem = cpu->memory();
    std::array<uint8_t, 8> word{1};
    expect(mem.read(end - 8, word) == CopyResult::ok && word == std::array<uint8_t, 8>{},
           "tail_zero");
    word.fill(0xff);
    expect(mem.read(end - 4, word) != CopyResult::ok && word[0] == 0xff &&
           mem.write(end - 4, word) != CopyResult::ok &&
           mem.write(end, word) != CopyResult::ok, "tail_suffix_access");
    constexpr uint64_t payload = 0x1122334455667788;
    auto run = [&](uint64_t pc, uint64_t address) {
        auto thread = cpu->create({.rip = pc, .rax = payload, .rdi = address});
        return cpu->run(thread, 4, Clock::now() + 1s);
    };
    auto first = cpu->create({.rip = code + 4, .rax = payload, .rdi = end - 8});
    expect(cpu->run(first, 4, Clock::now() - 1s).reason == Reason::cancelled &&
           !cpu->began_execution(), "tail_initial_deadline");
    expect(cpu->run(first, 4, Clock::now() + 1s, code + 4).reason == Reason::stopped &&
           !cpu->began_execution(), "tail_initial_stop");
    auto load_once = cpu->run(first, 4, Clock::now() + 1s, code + 7);
    expect(load_once.reason == Reason::stopped && load_once.state.rax == 0 &&
           cpu->began_execution(), "tail_partial_copy");
    expect(run(code, end - 8).reason == Reason::service &&
           mem.read(end - 8, word) == CopyResult::ok && std::bit_cast<uint64_t>(word) == payload,
           "tail_guest_store");
    const std::array<uint8_t, 8> original{1, 2, 3, 4, 5, 6, 7, 8};
    expect(mem.write(end - 8, original) == CopyResult::ok, "tail_seed");
    auto split = run(code, end - 4);
    expect(split.reason == Reason::fault && split.detail == "write_protected" &&
           split.fault_address == end && split.state.rip == code &&
           mem.read(end - 8, word) == CopyResult::ok && word == original, "tail_split_write");
    auto load = run(code + 4, end - 8);
    expect(load.reason == Reason::service && load.state.rax == std::bit_cast<uint64_t>(original),
           "tail_unaligned_load");
    auto wide = run(code + 8, end - 8);
    expect(wide.reason == Reason::fault && wide.detail == "write_protected" &&
           wide.fault_address == end && mem.read(end - 8, word) == CopyResult::ok &&
           word == original, "tail_split_vector_write");
    auto denied_load = run(code + 4, end - 4);
    expect(denied_load.reason == Reason::fault && denied_load.detail == "read_protected" &&
           denied_load.fault_address == end && denied_load.state.rax == payload, "tail_split_load");
    auto denied = run(code, end);
    expect(denied.reason == Reason::fault && denied.detail == "write_protected" &&
           denied.fault_address == end, "tail_store_allowed");

    // Only the second store can be rolled back, even in a single TB.
    auto second = run(code + sizeof(program) - 9, end - 8);
    expect(second.reason == Reason::fault && second.fault_address == end &&
           mem.read(end - 8, word) == CopyResult::ok &&
           std::bit_cast<uint64_t>(word) == payload, "tail_second_store");

    // The next fetch can fault before the next instruction hook runs.
    constexpr auto call = code + sizeof(program) - 2;
    for (auto target : {base + 4096, base}) {
        expect(mem.write(end - 8, original) == CopyResult::ok, "tail_call_seed");
        auto thread = cpu->create({.rip = call, .rsp = end, .rax = target});
        auto jump = cpu->run(thread, 4, Clock::now() + 1s);
        expect(jump.reason == Reason::fault &&
               jump.detail == (target == base ? "execute_protected" : "execute_unmapped") &&
               jump.state.rip == target && jump.fault_address == target && jump.state.rsp == end - 8 &&
               mem.read(end - 8, word) == CopyResult::ok && std::bit_cast<uint64_t>(word) == call + 2,
               "tail_call_return_pc");
    }
}

static void paused_jump_state() {
    auto cpu = unicorn();
    constexpr uint64_t data = 0x500000;
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    constexpr uint8_t program[]{
        0x48, 0x8b, 0x1f,             // mov rbx, [rdi]
        0x4c, 0x8b, 0x67, 8,          // mov r12, [rdi+8]
        0x4c, 0x8b, 0x6f, 16,         // mov r13, [rdi+16]
        0x4c, 0x8b, 0x77, 24,         // mov r14, [rdi+24]
        0x4c, 0x8b, 0x7f, 32,         // mov r15, [rdi+32]
        0xd9, 0x6f, 40,               // fldcw [rdi+40]
        0x0f, 0xae, 0x57, 44,         // ldmxcsr [rdi+44]
        0xcc, 0x48, 0x89, 0xd8, 0xcc  // int3, mov rax, rbx, int3
    };
    cpu->write(code, program);
    using Input = std::array<uint64_t, 6>;
    constexpr Input a{0x1111111100000001, 0x2222222200000002, 0x3333333300000003,
                      0x4444444400000004, 0x5555555500000005, 0x00003f800000077f};
    constexpr Input b{0xfedcba9876543210, 12, 13, 14, 15, 0x00005f8000000b7f};
    auto pause = [&](const Input& values) {
        cpu->write(data, std::bit_cast<std::array<uint8_t, sizeof(Input)>>(values));
        auto id = cpu->create({.rip=code, .rdi=data});
        const auto result = cpu->run(id, 16, Clock::now() + 1s);
        expect(result.reason == Reason::service && result.trap_pc == code + 26, "jump_state_pause");
        return id;
    };
    auto verify = [&](unsigned id, const Input& values) {
        const auto s = cpu->jump_state(id);
        expect(s.rbx == values[0] && s.r12 == values[1] && s.r13 == values[2] &&
               s.r14 == values[3] && s.r15 == values[4], "jump_state_gprs");
        expect(s.fpcw == uint16_t(values[5]) && s.mxcsr == values[5] >> 32, "jump_state_control");
    };
    const auto first = pause(a);
    verify(first, a);
    const auto second = pause(b);
    verify(first, a);
    verify(second, b);
    const auto resumed = cpu->run(first, 4, Clock::now() + 1s);
    expect(resumed.reason == Reason::service && resumed.state.rax == a[0], "jump_state_resume");
    verify(second, b);
}

static void replace_translated_text() {
    auto cpu = unicorn();
    cpu->map(code, 4096, 5);
    cpu->write(code, std::array<uint8_t, 4>{0xff, 0xc0, 0xeb, 0xfc}); // inc eax, loop
    auto id = cpu->create({.rip = code});
    auto warm = cpu->run(id, 4, Clock::now() + 1s);
    expect(warm.reason == Reason::budget && warm.state.rax == 2, "text_warmup");
    cpu->write(code + 2, std::array<uint8_t, 1>{0xcc});
    auto next = cpu->run(id, 4, Clock::now() + 1s);
    expect(next.reason == Reason::service && next.trap_pc == code + 2 &&
           next.state.rip == code + 3 && next.state.rax == 3, "stale_translation");
}

static void preparation_only() {
    auto cpu = preparation_engine();
    cpu->map(code, 4096, 5);
    cpu->write(code, std::array<uint8_t, 1>{0xcc});
    const auto id = cpu->create({.rip = code});
    expect(!prepare_arm_session(*cpu, Clock::now() + 1s), "preparation engine admitted");
    try {
        cpu->run(id, 1, Clock::now() + 1s);
    } catch (const std::logic_error& error) {
        expect(std::string_view(error.what()) == "preparation_only" &&
               !cpu->began_execution(), "preparation dispatch guard");
        return;
    }
    throw std::runtime_error("preparation engine dispatched");
}

int main() try {
    preparation_only();
    scoped_timestamps(*unicorn());
    if (fexcore_primary_available()) scoped_timestamps(*fexcore());
    clzero(*unicorn());
    if (fexcore_primary_available()) clzero(*fexcore());
    paused_jump_state();
    replace_translated_text();
    vectors();
    for (bool guarded : {false, true}) {
        partial_page(32, guarded);
        partial_page(31, guarded);
    }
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
