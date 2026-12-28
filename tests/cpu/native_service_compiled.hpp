#pragma once
#include "cpu/native_service_text.hpp"
#include "cpu/native_session.hpp"
#include "runtime/direct_service_calls.hpp"
#include "services/scalar_math.hpp"
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <tuple>

namespace ps5::cpu::compiled_service {
#include "service_fixture.inc"

using Clock = std::chrono::steady_clock;
constexpr auto forever = Clock::time_point::max();
constexpr uint64_t code = 0x1800000, plt = code + 0x80, done = code + 0x100, stub = code + 0x200;
constexpr uint64_t data = code + 16384, slot = data + 4096, sp = data + 8192, tls = data + 2048;
using Word = std::array<uint8_t, 8>;
enum class Case {
    normal, missing, redirected, after_cancel, before_cancel, bad_slot, bad_stub, bad_text,
    slot_fence, stack_fence, unrelated_fence, short_budget, exhausted, disabled, miss,
    finite_deadline, stop_at_ret, resume_disabled, checked_prefix, unprepared
};

inline void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

inline void configure(bool enabled) {
    for (auto key : {"PS5_FEX_PRIMARY", "PS5_FEX_CONTINUOUS", "PS5_FEX_LAZY_STATE", "PS5_FEX_BANKS",
                     "PS5_EXPERIMENT_ARM_NATIVE", "PS5_EXPERIMENT_ARM_SERVICE_RESUME"})
        setenv(key, "1", 1);
    setenv("PS5_EXPERIMENT_ARM_RUNTIME", enabled ? "1" : "0", 1);
    setenv("PS5_FEX_TIMING", "0", 1);
}

// The production helper has a plain float ABI. Count its actual invocations
// independently of the dispatcher, and inject changes only *after* its effect.
struct Probe {
    Engine& cpu;
    Case test;
    runtime::DirectServiceCalls calls{cpu, code, code + 8192};
    std::stop_source cancel{};
    uint64_t invoked{};
    uint32_t argument{};
    static inline thread_local Probe* active{};
    ~Probe() { active = nullptr; }

    static float invoke(float x) {
        auto& p = *active;
        ++p.invoked;
        p.argument = std::bit_cast<uint32_t>(x);
        const auto result = services::guest_cosf(x);
        if (p.test == Case::after_cancel) p.cancel.request_stop();
        if (p.test == Case::redirected)
            check(p.cpu.memory().write(sp - 8, std::bit_cast<Word>(code + 0x40)) == CopyResult::ok,
                  "change live return");
        return result;
    }
    static NativeScalarService::Helper admit(void* context, uint64_t trap, uint64_t rsp, uint64_t fs,
                                              uint64_t ret, uint64_t address, uint64_t jump) {
        auto& p = *static_cast<Probe*>(context);
        if (trap != stub || rsp != sp - 8 || fs != tls || address != slot || jump != plt ||
            !p.calls.compiled(ret, address, jump) || p.test == Case::miss) return nullptr;
        return invoke;
    }
};

inline auto observe(const Exit& e) {
    return std::tuple{e.reason, e.detail, e.trap_pc, e.fault_address,
                      std::bit_cast<std::array<uint64_t, 12>>(e.state)};
}

inline auto run(Engine& cpu, Case test, uint32_t lane, unsigned rounds = 1, bool compiled = true) {
    auto* native = native_service_text(cpu);
    if (native) enable_native_instruction_guard(cpu);
    const auto entry = code + (rounds > 1 ? 0x60 : test == Case::missing ? 0x20 : 0);
    const auto ret = entry + 5;
    const auto start_pc = test == Case::checked_prefix ? entry - 3 : entry;
    cpu.map(code - 4096, 12288, 5);
    cpu.map(data, 16384, 6);
    cpu.protect_data(data, 16384, 6);
    cpu.write(code, service_image);
    cpu.write(code - 4096, service_seed);
    if (test == Case::checked_prefix)
        cpu.write(start_pc, std::array<uint8_t,3>{0x83,0xf0,0x55}); // checked XOR before CALL
    cpu.write(done, std::array<uint8_t, 1>{0xcc});
    cpu.write(done + 1, service_dump);
    cpu.write(stub, std::array<uint8_t, 2>{0xcc, 0xc3});
    cpu.write(stub + 16, std::array<uint8_t, 2>{0xcc, 0xc3});
    cpu.write(slot, std::bit_cast<Word>(stub));
    std::array<uint8_t, 512> seed;
    for (unsigned i = 0; i < seed.size(); ++i) seed[i] = uint8_t(3 + 37 * i);
    std::memcpy(seed.data(), &lane, 4);
    cpu.write(data, seed);
    const auto id = cpu.create({.rip=code-4096, .rsp=sp, .fs=tls, .rax=0x80000000,
        .rdi=data, .r11=19, .rsi=data+1024, .rdx=1, .rcx=rounds, .r8=start_pc, .r9=47, .rbp=sp+128});
    if (native && test != Case::unprepared) {
        const auto* option = std::getenv("PS5_EXPERIMENT_ARM_RUNTIME");
        const bool enabled = option && std::string_view(option) == "1";
        check(prepare_arm_session(cpu, Clock::now() + std::chrono::seconds(5)) == enabled,
              "service admission");
    }
    check(cpu.run(id, 64, forever, start_pc).reason == Reason::stopped, "load service state");
    Probe p{cpu, test};
    Probe::active = &p;
    p.calls.remember(ret, slot);
    if (test == Case::before_cancel) p.cancel.request_stop();
    if (test == Case::bad_text) cpu.write(code+7, std::array<uint8_t, 1>{0x1e}); // store R11
    if (test == Case::bad_stub) cpu.write(stub+1, std::array<uint8_t, 2>{0x90, 0xc3});
    auto redirect = [&] { cpu.write(slot, std::bit_cast<Word>(stub + 16)); };
    if (test == Case::bad_slot) redirect();
    unsigned joined = 0;
    const bool fence = test == Case::stack_fence || test == Case::slot_fence || test == Case::unrelated_fence;
    if (fence) {
        const GpuWriteRange range{test == Case::slot_fence ? slot :
                                  test == Case::stack_fence ? sp - 8 : data + 12288, 8};
        check(cpu.defer_gpu_writes({&range, 1}, [&] {
            if (test != Case::unrelated_fence) check(!p.invoked, "effect before publication");
            ++joined;
            if (test == Case::slot_fence) redirect();
        }), "install service fence");
    }

    const auto budget = test == Case::short_budget ? 2u : 64u;
    const auto deadline = test == Case::finite_deadline ? Clock::now() + std::chrono::seconds(3) : forever;
    const auto stop = test == Case::stop_at_ret ? stub + 1 : 0;
    const bool pending = test == Case::redirected || test == Case::after_cancel;
    const bool nonfinite = !std::isfinite(std::bit_cast<float>(lane));
    const auto* pages = std::getenv("PS5_FEX_GPU_PAGES");
    const bool hit = native && compiled && !nonfinite && (test == Case::normal || test == Case::missing ||
        (test == Case::unrelated_fence && (!pages || std::string_view(pages) == "1")));
    uint64_t hits = 0;
    const auto start = Clock::now();
    auto dispatch = [&](unsigned quantum) {
        NativeScalarService request{&p, Probe::admit, p.cancel.get_token(), test == Case::exhausted ? 0u : rounds};
        if (!native || !compiled) return cpu.run(id, quantum, deadline, stop);
        // Snapshot before resuming a pending C3. Missing continuations
        // return directly after replenishing the whole execution budget.
        const bool profile = rounds == 1 && (test == Case::normal || test == Case::missing ||
                                             test == Case::after_cancel);
        if (profile) cpu.profile_frame(1);
        auto e = native->run_with_scalar(id, quantum, deadline, stop, request);
        if (profile) cpu.profile_frame(2);
        hits += request.completed;
        if (pending) {
            check(request.pending_ret == ret && !request.completed && p.invoked == 1 &&
                  e.reason == Reason::stopped && e.state.rip == stub+1 && e.state.rsp == sp-8,
                  "helper did not stop at pending C3");
            return cpu.run(id, 64, forever);
        }
        check(!request.pending_ret, "unexpected pending C3");
        return e;
    };
    auto e = dispatch(budget);
    if (test == Case::short_budget) {
        check(e.reason == Reason::budget && e.state.rip == stub && e.state.rsp == sp-8 && !p.invoked,
              "spent budget at service");
        e = cpu.run(id, 64, forever);
    }
    const bool redirected = test == Case::bad_slot || test == Case::slot_fence;
    if (!hit && !(native && pending))
        check(!p.invoked && e.reason == Reason::service && e.trap_pc == (redirected ? stub+16 : stub),
              "miss consumed a trap or invoked the helper");
    while (e.reason == Reason::service && e.trap_pc == (redirected ? stub+16 : stub)) {
        check(!hit && p.invoked < rounds && e.state.rip == e.trap_pc+1 && e.state.rsp == sp-8 &&
              runtime::service_guard::stack_word(p.calls, sp-8) == ret, "duplicate or misplaced import");
        if (!redirected && test != Case::bad_stub) {
            check(p.calls.known(ret, slot) ||
                  runtime::service_guard::direct_return(cpu, code, code+8192, ret, slot), "ordinary caller");
            check(runtime::service_guard::slot_and_stub(p.calls, slot, stub), "ordinary slot or stub");
            try {
                cpu.set_scalar_result(id, Probe::invoke(cpu.scalar_args(id)[0]));
                check(!nonfinite, "accepted nonfinite argument");
            } catch (const std::runtime_error& error) {
                check(nonfinite && std::string_view(error.what()) == "unsupported_cosf_argument",
                      "wrong cosf rejection");
            }
        }
        if (rounds == 1) {
            e = cpu.run(id, 64, forever);
            break;
        }
        const auto checked = cpu.try_checked_service_ret(id, 64, forever, ret, e);
        check(checked && checked->reason == Reason::stopped, "benchmark checked RET");
        e = dispatch(64);
    }
    const auto elapsed = Clock::now() - start;
    check(hits == (hit ? rounds : 0) && p.invoked == (redirected || test == Case::bad_stub ? 0 : rounds),
          "wrong number of compiled returns or helper invocations");
    if (p.invoked && rounds == 1) check(p.argument == lane, "changed input bits");
    if (test == Case::missing) {
        check(e.reason == Reason::service && e.trap_pc == ret && e.state.rsp == sp, "missing continuation");
        e = cpu.run(id, 64, forever);
    }
    check(e.reason == Reason::service && e.trap_pc == done && e.state.rsp == sp, "final service");
    if (test == Case::unrelated_fence) check(!joined, "retired unrelated GPU output");
    cpu.finish_gpu_writes();
    check(joined == fence, "service fence retirement count");
    std::array<uint8_t, 16384> memory;
    cpu.read(data, memory);
    const auto dump = cpu.run(id, 64, forever);
    check(dump.reason == Reason::service && dump.trap_pc == done + sizeof(service_dump), "dump state");
    std::array<uint8_t, 512> vectors;
    cpu.read(data + 1056, vectors);
    check(!std::memcmp(vectors.data()+4, seed.data()+4, vectors.size()-4), "clobbered YMM lanes");
    const auto s = cpu.jump_state(id);
    if (rounds > 1)
        std::printf("calls=%u compiled=%llu ns_per_call=%.2f result=%08x\n", rounds, hits,
                    std::chrono::duration<double, std::nano>(elapsed).count()/rounds,
                    std::bit_cast<uint32_t>(cpu.scalar_args(id)[0]));
    return std::tuple{observe(e), observe(dump), s.rbx, s.r12, s.r13, s.r14, s.r15,
                      s.fpcw, s.mxcsr, memory, vectors};
}

inline void compare(Case test, uint32_t lane = 0x3fa00000) {
    std::fprintf(stderr, "compiled service case=%d lane=%08x\n", int(test), lane);
    configure(test != Case::disabled);
#ifdef PS5_ARM_DISPATCH_STATS
    if (test == Case::normal || test == Case::missing || test == Case::after_cancel)
        setenv("PS5_FEX_TIMING", "1", 1);
#endif
    if (test == Case::resume_disabled) setenv("PS5_EXPERIMENT_ARM_SERVICE_RESUME", "0", 1);
    const auto reference = run(*unicorn(), test, lane);
    auto trial = fexcore();
    check(native_service_text(*trial), "missing compiled service engine");
    check(reference == run(*trial, test, lane), "compiled service guest state");
}

inline void bench(bool compiled, bool miss) {
    configure(compiled);
    run(*fexcore(), miss ? Case::miss : Case::normal, 0x3fa00000, 100000, compiled);
}
}
