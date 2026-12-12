#include "ps5/cpu.hpp"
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
        0x48, 0x8b, 0x07,                   // read [rdi]
        0x48, 0x89, 0x07,                   // write [rdi]
        0x0f, 0x0b,                         // ud2
        0xeb, 0xfe                          // spin
    };
    cpu->write(code, program);
    auto limit = Clock::now() + 1s;
    auto id = cpu->create({code});
    auto result = cpu->run(id, 0, limit);
    expect(result.reason == Reason::budget && result.state.rip == code, "zero_budget");
    result = cpu->run(id, 1, limit);
    expect(result.reason == Reason::budget && result.state.rip == code + 1, "one_instruction");
    result = cpu->run(id, 1, limit);
    expect(result.reason == Reason::service && result.state.rip == code + 2, "service");
    cpu->set_r11(id, 42);
    result = cpu->run(id, 5, limit, code + 5);
    expect(result.reason == Reason::stopped && result.state.rax == 42, "service_return");

    cpu->map(code + 4096, 4096, 6);
    for (auto offset : {6, 8, 10, 12, 15, 18, 4096}) {
        auto thread = cpu->create({.rip = code + offset, .rdi = offset == 15 ? code : 0});
        result = cpu->run(thread, 16, limit);
        expect(result.reason == Reason::fault, "fault_or_mediation");
        if (offset == 6 || offset == 8) expect(result.detail == "unsupported_syscall", "syscall");
        if (offset == 10) expect(result.detail == "unsupported_interrupt", "interrupt");
    }
    auto spin = cpu->create({code + 20});
    result = cpu->run(spin, UINT64_MAX, Clock::now() + 2ms);
    expect(result.reason == Reason::cancelled && result.detail == "deadline", "deadline");
}

static double interrupt_loop() {
    auto cpu = unicorn();
    cpu->map(code, 4096, 5);
    constexpr uint8_t program[] = {0x48, 0xff, 0xc0, 0xeb, 0xfb}; // inc rax; jmp -5
    cpu->write(code, program);
    auto id = cpu->create({code});
    auto limit = Clock::now() + 2s;
    auto started = cpu->run(id, 2000, limit);
    expect(started.reason == Reason::budget && started.state.rax == 1000, "spin_not_started");
    Clock::time_point request;
    std::thread timer([&] {
        std::this_thread::sleep_for(2ms);
        request = Clock::now();
        cpu->cancel();
    });
    auto result = cpu->run(id, UINT64_MAX, limit);
    auto end = Clock::now();
    timer.join();
    expect(result.reason == Reason::cancelled && result.detail == "cancelled" &&
           result.state.rax > started.state.rax, "loop_not_cancelled");
    expect(end - request <= 100ms, "cancellation_latency");
    return std::chrono::duration<double, std::milli>(end - request).count();
}

int main() try {
    smoke();
    printf("{\"cancellation_ms\":%.6f}\n", interrupt_loop());
}
catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
