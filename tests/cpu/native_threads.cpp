#include "cpu/native_threads.hpp"
#ifdef PS5_ARM_WORKER_SHADOW
#include "cpu/native_worker_shadow.hpp"
#endif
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
    require(first == a.id() && second == b.id() && first != second && first != std::this_thread::get_id() &&
            second != std::this_thread::get_id(), "distinct hosts");
    auto fail = [] { throw 42; };
    try {
        a.invoke(fail);
        throw std::runtime_error("missing worker exception");
    } catch (int n) {
        require(n == 42, "worker exception");
    }
    const auto owner = std::this_thread::get_id();
    unsigned phase = 0;
    auto roundtrip = [&] {
        phase = 1;
        try {
            a.on_owner([&] {
                require(owner == std::this_thread::get_id() && phase == 1, "wrong caller");
                a.on_owner([&] { phase = 2; });
                throw 23;
            });
            throw std::runtime_error("missing caller exception");
        } catch (int n) {
            require(n == 23 && phase == 2, "caller exception");
        }
        require(first == std::this_thread::get_id(), "worker did not resume");
        a.on_owner([&] { phase = 3; });
        require(phase == 3, "second caller publication");
    };
    a.invoke(roundtrip);
    auto propagate = [&] { a.on_owner(fail); };
    try {
        a.invoke(propagate);
        throw std::runtime_error("missing propagated exception");
    } catch (int n) {
        require(n == 42, "propagated exception");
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
    auto borrow = [&] {
        a.on_owner([&] {
            require(owner == std::this_thread::get_id(), "borrowed wrong caller");
            ++value;
        });
    };
    const auto begin = Clock::now();
    for (unsigned i = 0; i < count; ++i) a.invoke(borrow);
    const auto total = std::chrono::duration<double, std::nano>(Clock::now() - begin);
    require(value == expected + count, "missed caller publication");
    std::printf("worker_with_owner_callback_ns %.2f checksum %llu\n", total.count() / count, value);
}

static void run(bool enabled, bool fences) {
    if (fences) setenv("PS5_EXPERIMENT_ARM_WORKER_FENCES", "1", 1);
    else unsetenv("PS5_EXPERIMENT_ARM_WORKER_FENCES");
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
    unsigned callbacks = 0;
    const auto owner = std::this_thread::get_id();
    const auto host = [&](unsigned id) { return arm_native::host_id(*cpu, id); };
    const auto first = host(ids[1]), second = host(ids[2]);
    require(host(ids[0]) == std::thread::id{} && (!enabled ||
            (first != second && first != owner && second != owner &&
             first != std::thread::id{} && second != std::thread::id{})), "wrong host assignment");
    constexpr uint64_t label = data+8, target = data+16;
    using Word = std::array<uint8_t, 8>;
    auto get = [&](uint64_t address) {
        Word bytes;
        cpu->read(address, bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    // The same child polls the virtual ticket, adds its seed and acknowledges.
    const auto poll = cpu->create({.rip=code, .rdi=label, .rsi=1});
    const auto load = cpu->create({.rip=code, .rdi=target, .rsi=2});
    const std::array frame{GpuWriteRange{label, 8, 10}, GpuWriteRange{target, 8}};
    require(cpu->defer_gpu_writes(frame, [&] {
        require(owner == std::this_thread::get_id(), "retirement left owner");
        ++callbacks;
        if (enabled && fences) {
            auto rejected = [](auto attempt) {
                try {
                    attempt();
                } catch (const std::logic_error& e) {
                    require(std::string_view(e.what()) == "worker_fence_reentry", "wrong reentry error");
                    return;
                }
                throw std::runtime_error("reentered suspended quantum");
            };
            rejected([&] { cpu->run(load, 1, limit); });
            rejected([&] { cpu->run(ids[0], 1, limit); });
            rejected([&] { release_guest_host(*cpu, load); });
        }
        cpu->finish_gpu_writes();
        require(get(label) == 0, "ticket leaked into publication");
        cpu->write(label, std::bit_cast<Word>(uint64_t{10}));
        require(cpu->defer_gpu_writes(std::array{frame[1]}, [&] {
            require(owner == std::this_thread::get_id(), "nested retirement left owner");
            require(cpu->memory().write(target, std::bit_cast<Word>(uint64_t{40})) == CopyResult::ok,
                    "nested writeback");
        }), "nested fence");
        cpu->finish_gpu_writes();
    }), "cannot defer");
    step(2);
    require(!callbacks, "adjacent access drained");
    const auto after_gap = arm_native::thread_stats(*cpu);
    require(after_gap.handoffs == before.handoffs + unsigned(enabled && fences) &&
            after_gap.workers == before.workers, "disjoint child route");
    const auto ack = cpu->run(poll, 64, limit);
    require(ack.reason == Reason::service && ack.state.rax == 11 && !callbacks, "ticket drained");
    const auto read = cpu->run(load, 64, limit);
    require(read.reason == Reason::service && read.state.rax == 42 && callbacks == 1 &&
            get(label) == 11 && get(target) == 42, "publication order");
    const auto after = arm_native::thread_stats(*cpu);
    require(after.gpu_owner_runs == 3 * unsigned(enabled && !fences) &&
            after.handoffs == before.handoffs + 3 * unsigned(enabled && fences), "GPU child route");
    require(first == host(ids[1]) && second == host(ids[2]), "worker replaced at GPU fence");
    release_guest_host(*cpu, poll);
    release_guest_host(*cpu, load);
#ifdef PS5_ARM_WORKER_SHADOW
    const auto resumes = arm_native::worker_shadow_stats(*cpu).resumes;
#endif
    step(2);
#ifdef PS5_ARM_WORKER_SHADOW
    require(arm_native::worker_shadow_stats(*cpu).resumes == resumes + unsigned(enabled && fences),
            "shadow followed owner reroute");
#endif
    require(get(data) == expected, "shared memory publication");
    for (auto i : {0, 1}) {
        constexpr unsigned count = 2000;
        const auto start = Clock::now();
        for (unsigned k = 0; k < count; ++k) step(i);
        auto duration = std::chrono::duration<double, std::nano>(Clock::now() - start);
        std::printf("engine_ns experiment=%d fences=%d guest=%d %.2f\n",
                    int(enabled), int(fences), i, duration.count() / count);
    }
    const auto prior = arm_native::thread_stats(*cpu);
    auto callback = create_constructor(*cpu, {.rip=code, .rdi=data});
    require(cpu->run(callback, 64, limit).reason == Reason::service &&
            arm_native::thread_stats(*cpu).handoffs == prior.handoffs, "exit callback changed hosts");
    release_guest_host(*cpu, ids[1]);
    release_guest_host(*cpu, ids[1]);
    require(arm_native::thread_stats(*cpu).active_workers == unsigned(enabled) &&
            host(ids[1]) == std::thread::id{} && second == host(ids[2]), "joined host still parked");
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
#ifdef PS5_ARM_WORKER_SHADOW
    const auto stats = arm_native::worker_shadow_stats(*cpu);
    require(!stats.unavailable && !stats.mismatches && stats.snapshots == arm_native::thread_stats(*cpu).handoffs,
            "worker capture accounting");
    require(enabled ? stats.restores >= 40 && stats.resumes > 2000 : !stats.resumes,
            "worker ownership and cross-context restore");
#endif
}

static void retirement_exit(bool fail) {
    auto cpu = fexcore();
    constexpr uint64_t code = 0x302000, data = 0x310000;
    cpu->map(code, 4096, 5);
    cpu->map(data, 16384, 6);
    cpu->protect_data(data, 16384, 6);
    // Load the fenced word and spin until cancelled.
    cpu->write(code, std::array<uint8_t,5>{0x48,0x8b,0x07,0xeb,0xfe});
    cpu->create({.rip=code});
    const auto child = cpu->create({.rip=code, .rdi=data});
    const auto owner = std::this_thread::get_id();
    unsigned attempts = 0;
    require(cpu->defer_gpu_writes(std::array{GpuWriteRange{data, 8}}, [&] {
        require(owner == std::this_thread::get_id(), "wrong exit callback host");
        ++attempts;
        if (fail) throw std::runtime_error("synthetic retirement failure");
        std::jthread cancel([&] { cpu->cancel(); });
    }), "exit fence");
    auto run_child = [&] { return cpu->run(child, 1ULL << 38, Clock::now() + 3s); };
    if (fail) {
        for (unsigned i = 0; i < 3; ++i) {
            try {
                if (i == 2) cpu->finish_gpu_writes();
                else run_child();
                throw std::runtime_error("lost failure");
            } catch (const std::runtime_error& e) {
                require(std::string_view(e.what()) == "synthetic retirement failure", "changed failure");
            }
        }
    } else {
        const auto result = run_child();
        require(result.reason == Reason::cancelled && result.detail == "cancelled", "cancel at fence");
    }
    const auto stats = arm_native::thread_stats(*cpu);
    require(attempts == 1 && stats.workers == 1 && stats.handoffs == (fail ? 2 : 1) &&
            !stats.gpu_owner_runs, "retirement retried or child migrated");
    release_guest_host(*cpu, child);
    require(!arm_native::thread_stats(*cpu).active_workers, "fence route survived exit");
}

#ifdef PS5_ARM_WORKER_SHADOW
// Inject disagreement in isolated copies only. No fault hooks in the engine.
static void coherence() {
    arm_native::WorkerBank checked{};
    checked.gpr[4] = 16;
    checked.ymm[15][3] = 1;
    uint64_t low[16][2]{}, high[16][2]{};
    high[15][1] = 1;
    low[0][0] = 1;   // live dirty
    high[1][1] = 2;  // not live
    arm_native::WorkerShadowStats stats;
    auto observe = [&](uint64_t rsp) { stats.check_pending(checked, rsp, 0x8005, 1, low, high); };
    observe(16);
    require(!stats.mismatches && stats.clean_vectors == 2, "wrong live-vector mask");
    observe(8);
    require(stats.mismatches == 1 && stats.rsp_mismatches == 1 && !stats.vector_mismatches,
            "missed duplicate RSP");
    high[15][1] ^= 1;
    observe(16);
    require(stats.mismatches == 2 && stats.vector_mismatches == 1, "missed high YMM");
    low[2][0] ^= 1;
    low[2][1] ^= 1;
    observe(8);
    require(stats.pending_checks == 4 && stats.clean_vectors == 8 && stats.mismatches == 3 &&
            stats.rsp_mismatches == 2 && stats.vector_mismatches == 3,
            "wrong per-observation or per-vector count");
}

static void shadow(bool enabled) {
    setenv("PS5_EXPERIMENT_ARM_WORKER_SHADOW", enabled ? "1" : "0", 1);
    setenv("PS5_FEX_LAZY_STATE", "1", 1);
    setenv("PS5_FEX_BANKS", "1", 1);
    auto cpu = fexcore();
    enable_native_instruction_guard(*cpu);
    constexpr uint64_t code = 0x1700000, data = code + 16384, trap = code + 128;
    // Generated ADD/RET in the native fixture, then a sequence of service exits.
    constexpr uint8_t image[]{
        0xe8,16,0,0,0, 0x48,0x83,0xc6,4, 0x48,0x83,0xc7,4, 0x83,0xe9,1, 0x75,0xee,
        0xcc,0xcc,0xcc, 0x8b,0x16, 0xe8,3,0,0,0, 0x89,7,0xc3,
        0x83,0xfa,0,0x74,3, 1,0xd0,0xc3, 0x83,0xf0,0x55,0xc3};
    cpu->map(code,8192,5);
    cpu->map(data,16384,6);
    cpu->protect_data(data,16384,6);
    cpu->write(code,image);
    cpu->write(trap,std::array<uint8_t,4>{0xcc,0xcc,0xcc,0xcc});
    cpu->write(data,std::bit_cast<std::array<uint8_t,8>>(trap));
    const auto owner=cpu->create({.rip=trap});
    const auto child=cpu->create({.rip=code+36, .rsp=data, .fs=data+4096, .rax=4, .rdx=5});
    const auto limit=Clock::now()+10s;
    const auto stats=[&]{return arm_native::worker_shadow_stats(*cpu);};
    cpu->set_double_result(child,-1.25);
    auto result=cpu->run(child,64,limit);
    require(result.reason==Reason::service && result.state.rax==9 && result.state.rsp==data+8 &&
            result.state.fs==data+4096 && result.trap_pc==trap,"bad child export");
    require(stats().pending==unsigned(enabled),"pending GPR capture");
    require(stats().pending_checks == unsigned(enabled) && stats().clean_vectors == 16*unsigned(enabled),
            "initial live bank");
    // Change XMM0 while the lazy bank still owns the registers. A zero
    // budget republishes the shadow before switching forces a real spill.
    cpu->set_double_result(child,-3.25);
    require(cpu->run(child,0,limit).reason==Reason::budget && !stats().resumes &&
            stats().pending==2*unsigned(enabled),"dirty lazy vector capture");
    // The owner write broke snapshot continuity. The zero-budget entry and
    // return must still check RSP and the remaining 15 clean vector slots.
    require(stats().pending_checks == 3*unsigned(enabled) && stats().clean_vectors == 46*unsigned(enabled) &&
            !stats().rsp_mismatches && !stats().vector_mismatches, "pending after owner write");
    require(cpu->run(owner,64,limit).reason==Reason::service,"main dispatch");
    require(cpu->run(child,64,limit).trap_pc==trap+1 && cpu->double_arg(child,0)==-3.25,
            "worker restore");
    require(stats().resumes==unsigned(enabled) && stats().restores==unsigned(enabled),"restore count");
    auto decline=[&](auto mutation) {
        const auto before=stats().resumes;
        mutation();
        require(cpu->run(child,0,limit).reason==Reason::budget && stats().resumes==before,
                "preserved stale shadow");
        require(cpu->run(child,0,limit).reason==Reason::budget && stats().resumes==before+enabled,
                "did not re-arm");
    };
    decline([&]{cpu->set_rax(child,9);});
    decline([&]{cpu->set_r11(child,1);});
    decline([&]{cpu->set_scalar_result(child,1.5f);});
    decline([&]{cpu->set_double_result(child,-2.25);});
    decline([&]{cpu->reset_thread(child,{.rip=trap, .fs=data, .rdi=111});});
    decline([&]{release_guest_host(*cpu,child);});
    result=cpu->run(child,64,limit);
    require(result.reason==Reason::service && result.state.rdi==111 && result.state.fs==data,
            "worker reset");
    require(stats().snapshots==(enabled ? arm_native::thread_stats(*cpu).handoffs : 0) &&
            !stats().unavailable && !stats().mismatches, "bank mismatch");
}
#endif

int main() try {
    setenv("PS5_FEX_PRIMARY", "1", 1);
    setenv("PS5_FEX_CONTINUOUS", "1", 1);
    handoff();
    setenv("PS5_EXPERIMENT_ARM_NATIVE", "1", 1);
    require(!arm_native_active(*unicorn()), "non-native execution leakage");
    require(!arm_native_service_timing(*unicorn()), "non-native timing leakage");
#ifdef PS5_ARM_WORKER_SHADOW
    coherence();
    shadow(false);
    shadow(true);
#endif
    run(false, true);
    run(true, false);
    run(true, true);
    retirement_exit(false);
    retirement_exit(true);
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
