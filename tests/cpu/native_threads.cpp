#include "cpu/native_threads.hpp"
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

using namespace ps5::cpu;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

static void require(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

static void handoff() {
    arm_native::Worker a, b;
    std::thread::id first, second;
    auto identify = [&] { first = std::this_thread::get_id(); };
    a.invoke(identify);
    auto other = [&] { second = std::this_thread::get_id(); };
    b.invoke(other);
    require(first != second && first != std::this_thread::get_id() &&
            second != std::this_thread::get_id(), "distinct hosts");
    auto fail = [] { throw 42; };
    try {
        a.invoke(fail);
        throw std::runtime_error("missing worker exception");
    } catch (int n) {
        require(n == 42, "worker exception");
    }
    uint64_t value = 1;
    auto update = [&] {
        require(first == std::this_thread::get_id(), "wrong host");
        value = 3 * value + 1;
    };
    constexpr unsigned count = 10000;
    uint64_t expected = value;
    const auto start = Clock::now();
    for (unsigned i = 0; i < count; ++i) {
        expected = 3 * expected + 1;
        a.invoke(update);
        require(value == expected, "missed publication");
    }
    const auto elapsed = std::chrono::duration<double, std::nano>(Clock::now() - start);
    std::printf("synchronous_worker_ns %.2f checksum %llu\n", elapsed.count() / count, value);
}

static void run(bool enabled) {
    setenv("PS5_EXPERIMENT_ARM_NATIVE", enabled ? "1" : "0", 1);
    auto cpu = fexcore();
    const auto* timing = std::getenv("PS5_FEX_TIMING");
    const bool detailed = !timing || std::string_view(timing) != "0";
    require(arm_native_active(*cpu) == enabled, "native execution gate");
    require(arm_native_service_timing(*cpu) == (enabled && detailed), "native timing gate");
    enable_native_instruction_guard(*cpu);
    constexpr uint64_t code = 0x302000, data = 0x310000;
    cpu->map(code, 4096, 5);
    cpu->map(data, 16384, 6);
    cpu->protect_data(data, 16384, 6);
    // Read shared data, add the per-thread seed, store, trap and repeat.
    constexpr uint8_t program[]{0x48,0x8b,0x07, 0x48,0x01,0xf0,
                                 0x48,0x89,0x07, 0xcc, 0xeb,0xf4};
    cpu->write(code, program);
    // FS-relative load exercises the checked fallback on a worker.
    constexpr uint8_t read_tls[]{0x64,0x48,0x8b,0x04,0x25,0,0,0,0,0xcc};
    cpu->write(code+32, read_tls);
    cpu->write(code+64, std::array<uint8_t,2>{0xeb,0xfe});
    const auto limit = Clock::now() + 10s;
    for (unsigned i = 0; i < 5; ++i) {
        auto t = create_constructor(*cpu, {.rip=code, .rdi=data});
        require(cpu->run(t, 64, limit).reason == Reason::service, "initializer");
    }
    std::array<unsigned, 3> ids;
    // Shared FS must not alias the guest contexts.
    for (unsigned i = 0; i < ids.size(); ++i)
        ids[i] = cpu->create({.rip=code, .fs=data, .rdi=data, .rsi=i+1});
    uint64_t expected = 0;
    auto step = [&](unsigned i) {
        const auto result = cpu->run(ids[i], 64, limit);
        expected += i+1;
        require(result.reason == Reason::service && result.trap_pc == code+9 &&
                result.state.fs == data && result.state.rax == expected &&
                result.state.rsi == i+1, "service or register state");
    };
    step(0);
    require(!arm_native::thread_stats(*cpu).workers, "main thread handoff");
    for (unsigned i = 0; i < 64; ++i) step(i%3);
    require(cpu->run(ids[1], 4, Clock::time_point{}).reason == Reason::cancelled, "deadline");
    require(cpu->run(ids[1], 1, limit).reason == Reason::budget, "budget");
    step(1);
    const auto before = arm_native::thread_stats(*cpu);
    require(before.workers == (enabled ? 2 : 0) && before.handoffs == (enabled ? 45 : 0),
            "worker reuse");
    bool owner_callback = false;
    const auto owner = std::this_thread::get_id();
    const GpuWriteRange range{data, 8};
    require(cpu->defer_gpu_writes({&range, 1}, [&] {
        owner_callback = owner == std::this_thread::get_id();
    }), "cannot defer");
    step(2);
    require(owner_callback && arm_native::thread_stats(*cpu).gpu_owner_runs == unsigned(enabled),
            "unsafe GPU publication");
    step(2);
    std::array<uint8_t, 8> bytes;
    cpu->read(data, bytes);
    require(std::bit_cast<uint64_t>(bytes) == expected, "shared memory publication");
    for (auto i : {0, 1}) {
        constexpr unsigned count = 2000;
        const auto start = Clock::now();
        for (unsigned k = 0; k < count; ++k) step(i);
        auto duration = std::chrono::duration<double, std::nano>(Clock::now() - start);
        std::printf("engine_ns experiment=%d guest=%d %.2f\n", int(enabled), i, duration.count() / count);
    }
    const auto prior = arm_native::thread_stats(*cpu);
    auto callback = create_constructor(*cpu, {.rip=code, .rdi=data});
    require(cpu->run(callback, 64, limit).reason == Reason::service &&
            arm_native::thread_stats(*cpu).handoffs == prior.handoffs, "exit callback changed hosts");
    release_guest_host(*cpu, ids[1]);
    release_guest_host(*cpu, ids[1]);
    require(arm_native::thread_stats(*cpu).active_workers == unsigned(enabled), "joined host still parked");
    step(1);
    require(arm_native::thread_stats(*cpu).active_workers == 2 * unsigned(enabled), "worker re-enqueue");
    const auto tls = cpu->create({.rip=code+32, .fs=data});
    const auto readback = cpu->run(tls, 8, limit);
    require(readback.reason == Reason::service && readback.state.rax == expected, "TLS fallback");
    const auto bad = cpu->create({.rip=code, .rdi=data+16384});
    const auto fault = cpu->run(bad, 8, limit);
    require(fault.reason == Reason::fault && fault.fault_address == data+16384, "worker fault");
    step(0);
    const auto loop = cpu->create({.rip=code+64});
    std::jthread cancel([&] { std::this_thread::sleep_for(5ms); cpu->cancel(); });
    auto exit = cpu->run(loop, 1ULL << 38, limit);
    cancel.join();
    require(exit.reason == Reason::cancelled && exit.detail == "cancelled", "worker cancellation");
}

int main() try {
    setenv("PS5_FEX_PRIMARY", "1", 1);
    setenv("PS5_FEX_CONTINUOUS", "1", 1);
    handoff();
    setenv("PS5_EXPERIMENT_ARM_NATIVE", "1", 1);
    require(!arm_native_active(*unicorn()), "non-native execution leakage");
    require(!arm_native_service_timing(*unicorn()), "non-native timing leakage");
    run(false);
    run(true);
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
