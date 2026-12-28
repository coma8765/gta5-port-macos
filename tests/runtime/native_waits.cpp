#include "cpu/native_threads.hpp"
#include "cpu/native_session.hpp"
#include "runtime/session.hpp"
#include "services/scoped_posix.hpp"
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string_view>

using namespace ps5;
namespace {
using Clock = std::chrono::steady_clock;
constexpr uint64_t code = 0x1700000, stub = code + 20, data = code + 16384;
constexpr unsigned rounds = 256;
constexpr std::array traps{runtime::Trap{stub, stub + 1}};

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

struct ReadyQueue {
    bool has_timed_waits() const { return false; }
    bool timed_ready(uint64_t) const { return false; }
    bool can_resume(uint64_t handle) const { return handle == data+24; }
};

void run(std::span<const uint8_t> image, bool native, const char* option, bool match = true, bool bounded = false) {
    setenv("PS5_EXPERIMENT_ARM_NATIVE", native ? "1" : "0", 1);
    setenv("PS5_EXPERIMENT_ARM_RUNTIME", option, 1);
    const bool keep = match && native && std::string_view(option) == "1";
    auto cpu = cpu::fexcore();
    check(cpu::arm_native_active(*cpu) == native, "wrong backend");
    cpu::enable_native_instruction_guard(*cpu);
    cpu->map(code, 4096, 5);
    constexpr auto bytes = 16384 + services::scoped_worker_limit * 4096;
    cpu->map(data, bytes, 6);
    cpu->protect_data(data, bytes, 6);
    cpu->write(code, image);
    if (!match) cpu->write(code+41, std::array<uint8_t,1>{0x27}); // unused XOR immediate
    // Each worker enters the generated load, call, add, store and RET
    // sequence. Its private stack returns to the preceding INT3 each time.
    const auto initial = [](unsigned i) -> cpu::Registers {
        return {.rip=stub+1, .rsp=data+16384+4096*(i-1)+16, .fs=data+4096+i*16,
                .rdi=data+16*i+8, .rsi=data+16*i};
    };
    auto prepare = [&](unsigned i) {
        std::array<uint64_t, rounds+4> stack;
        stack.fill(stub);
        auto regs = initial(i);
        cpu->write(regs.rsp, std::bit_cast<std::array<uint8_t,sizeof(stack)>>(stack));
        cpu->write(regs.rsi, std::bit_cast<std::array<uint8_t,4>>(uint32_t(i)));
        return regs;
    };
    const auto main = cpu->create({.rip=stub});
    const auto child = cpu->create(prepare(1));
    const auto limit = Clock::now() + std::chrono::seconds(10);
    check(!cpu::arm_session_active(*cpu) && cpu::prepare_arm_session(*cpu, limit) == keep &&
          cpu::arm_session_active(*cpu) == keep, "wrong worker admission");
    runtime::Session session(*cpu, std::array{child}, 64, 1024, keep && !bounded ? Clock::time_point::max() : limit);
    std::atomic_bool cancelled{};
    session.bind_cancellation(cancelled);
    auto& waits = session.waits;
    auto stats = [&] { return cpu::arm_native::thread_stats(*cpu); };
    const auto host = [&](unsigned id) { return cpu::arm_native::host_id(*cpu, id); };
    const auto owner = std::this_thread::get_id();
    auto step = [&](unsigned id, unsigned i, unsigned n) {
        auto event = waits.next(traps);
        const auto& r = event.exit.state;
        check(event.thread == id && event.exit.reason == cpu::Reason::service &&
              event.exit.trap_pc == stub && r.rip == stub + 1 && r.rax == i*n &&
              r.rdi == initial(i).rdi && r.rsi == initial(i).rsi && !r.rcx && !r.r8 && !r.r9 && !r.rbp &&
              r.rdx == i && r.rsp == initial(i).rsp + 8*n && r.fs == initial(i).fs,
              "guest state changed across wait");
        return event;
    };
    auto event = step(child, 1, 1);
    const auto first = host(child);
    check(!native || (first != std::thread::id{} && first != owner), "missing child host");
    unsigned published{};
    Clock::time_point start;
    for (unsigned n = 0; n < rounds + 3; ++n) {
        if (n == 3) start = Clock::now();
        if (n == 0) {
            check(waits.delay(event, 7, 1), "timer refused");
        } else if (n == 1) {
            waits.sleep_until_ready(event, 7);
            waits.notify_sleepers([&](uint64_t fs) { return fs == initial(1).fs; });
        } else if (n == 2) {
            waits.sleep_on_queue(event, 7);
            if (keep) {
                // Force a real fence on the first load after the queue wake.
                // The producer publishes on the calling host before the ADD.
                cpu->write(initial(1).rsi, std::array<uint8_t,4>{});
                check(cpu->defer_gpu_writes(std::array{cpu::GpuWriteRange{initial(1).rsi, 4}}, [&] {
                    check(std::this_thread::get_id() == owner && !published, "wrong GPU publisher");
                    cpu->write(initial(1).rsi, std::array<uint8_t,4>{1});
                    ++published;
                }), "missing wake fence");
            }
            waits.notify_queues(ReadyQueue{});
        } else {
            waits.park(event, 7);
        }
        check(!session.has_runnable() && stats().active_workers == unsigned(keep) &&
              host(child) == (keep ? first : std::thread::id{}), "park lifetime");
        waits.wake();
        auto saved = waits.next(traps);
        waits.validate(7);
        check(saved.thread == child && saved.exit.state.rax == n+1, "parked import changed");
        event = step(child, 1, n+2);
        check(!keep || (host(child) == first && published == unsigned(n >= 2)), "wrong wake route");
    }
    auto elapsed = std::chrono::duration<double, std::nano>(Clock::now() - start);
    cpu->profile_frame(1);
    std::array<uint8_t,4> output;
    cpu->read(initial(1).rdi, output);
    check(std::bit_cast<uint32_t>(output) == rounds+4, "lost guest store");
    check(stats().workers == (!native ? 0 : keep ? 1 : rounds+4) &&
          stats().handoffs == (native ? rounds+4 : 0) && !stats().gpu_owner_runs && session.ticks() == rounds+4,
          "host creation or guest dispatch count");
    std::printf("native=%d runtime=%s matched=%d park_resume_ns=%.2f workers=%u checksum=%llu\n",
                native, option, match, elapsed.count()/rounds, stats().workers, event.exit.state.rax);
    session.retire(child);
    check(!stats().active_workers && host(child) == std::thread::id{}, "retired worker retained");
    if (!keep) return;

    // Exercise every scoped slot, including reuse of the retired context.
    std::array<unsigned, services::scoped_worker_limit> ids;
    std::array<std::thread::id, ids.size()> hosts;
    std::set<std::thread::id> distinct{owner, std::thread::id{}};
    cpu->reset_thread(child, prepare(1));
    for (unsigned i = 0; i < ids.size(); ++i) {
        ids[i] = i ? cpu->create(prepare(i+1)) : child;
        session.enqueue(ids[i]);
    }
    for (unsigned i = 0; i < ids.size(); ++i) {
        auto pending = step(ids[i], i+1, 1);
        check(!pending.exit.state.r11 && cpu->double_arg(ids[i]) == 0, "slot inherited stale state");
        hosts[i] = host(ids[i]);
        check(distinct.insert(hosts[i]).second, "child host alias");
        waits.park(pending, i+1);
    }
    check(!session.has_runnable() && stats().active_workers == ids.size(), "parked capacity");
    // Every child is asleep. The caller has exclusive engine ownership.
    session.enqueue(main);
    check(waits.next(traps).thread == main && host(main) == std::thread::id{} &&
          stats().workers == ids.size()+1, "main handoff");
    session.retire(main);
    waits.wake();
    for (unsigned i = 0; i < ids.size(); ++i) {
        check(waits.next(traps).thread == ids[i], "wrong worker resumed");
        waits.validate(i+1);
        cpu->set_r11(ids[i], i+100);
        cpu->set_double_result(ids[i], i+0.25);
    }
    for (unsigned i = 0; i < ids.size(); ++i) {
        check(step(ids[i], i+1, 2).exit.state.r11 == i+100 &&
              cpu->double_arg(ids[i]) == i+0.25 && host(ids[i]) == hosts[i], "host or state changed");
        session.retire(ids[i]);
    }
    check(!stats().active_workers && stats().workers == ids.size()+1, "slot cleanup or reuse");

    cpu->reset_thread(child, prepare(1));
    session.enqueue(child);
    auto pending = step(child, 1, 1);
    check(!pending.exit.state.r11 && !cpu->double_arg(child) && waits.delay(pending, 7, 5'000'000),
          "reused slot retained state or refused timer");
    const auto before = stats();
    std::jthread stop([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        cancelled = true;
        cpu->cancel();
    });
    try {
        waits.next(traps);
        throw std::runtime_error("missed cancellation");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "cancelled", "unexpected parked exit");
    }
    check(!session.has_runnable() && stats().handoffs == before.handoffs, "cancelled child dispatched");
}
}

int main(int argc, char** argv) {
    setenv("PS5_EXPERIMENT_ARM_WORKER_FENCES", "1", 1);
    std::array<uint8_t,43> image;
    check(argc == 2 && std::ifstream(argv[1], std::ios::binary).read(
              reinterpret_cast<char*>(image.data()), image.size()), "missing generated fixture");
    run(image, false, "1");
    run(image, true, "1", false);
    run(image, true, "0");
    run(image, true, "1");
    run(image, true, "1", true, true);
    run(image, true, "0");
}
