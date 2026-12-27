#include "cpu/native_threads.hpp"
#include "runtime/session.hpp"
#include "services/scoped_posix.hpp"
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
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

void run(std::span<const uint8_t> image, bool native, const char* option) {
    setenv("PS5_EXPERIMENT_ARM_NATIVE", native ? "1" : "0", 1);
    setenv("PS5_EXPERIMENT_ARM_RUNTIME", option, 1);
    const bool keep = native && std::string_view(option) == "1";
    auto cpu = cpu::fexcore();
    check(cpu::arm_native_active(*cpu) == native, "wrong backend");
    cpu::enable_native_instruction_guard(*cpu);
    cpu->map(code, 4096, 5);
    constexpr auto bytes = 16384 + services::scoped_worker_limit * 4096;
    cpu->map(data, bytes, 6);
    cpu->protect_data(data, bytes, 6);
    cpu->write(code, image);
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
    cpu->create({.rip=stub}); // The primary owns a separate host.
    const auto child = cpu->create(prepare(1));
    runtime::Session session(*cpu, std::array{child}, 64, 1024, Clock::time_point::max());
    auto& waits = session.waits;
    auto stats = [&] { return cpu::arm_native::thread_stats(*cpu); };
    auto step = [&](unsigned id, unsigned i, unsigned n) {
        auto event = waits.next(traps);
        const auto& r = event.exit.state;
        check(event.thread == id && event.exit.reason == cpu::Reason::service &&
              event.exit.trap_pc == stub && r.rip == stub + 1 && r.rax == i*n &&
              r.rdx == i && r.rsp == initial(i).rsp + 8*n && r.fs == initial(i).fs,
              "guest state changed across wait");
        return event;
    };
    auto event = step(child, 1, 1);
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
            waits.notify_queues(ReadyQueue{});
        } else {
            waits.park(event, 7);
        }
        check(!session.has_runnable() && stats().active_workers == unsigned(keep), "park lifetime");
        waits.wake();
        auto saved = waits.next(traps);
        waits.validate(7);
        check(saved.thread == child && saved.exit.state.rax == n+1, "parked import changed");
        event = step(child, 1, n+2);
    }
    auto elapsed = std::chrono::duration<double, std::nano>(Clock::now() - start);
    cpu->profile_frame(1);
    std::array<uint8_t,4> output;
    cpu->read(initial(1).rdi, output);
    check(std::bit_cast<uint32_t>(output) == rounds+4, "lost guest store");
    check(stats().workers == (!native ? 0 : keep ? 1 : rounds+4) &&
          stats().handoffs == (native ? rounds+4 : 0) && session.ticks() == rounds+4,
          "host creation or guest dispatch count");
    std::printf("native=%d runtime=%s park_resume_ns=%.2f workers=%u checksum=%llu\n",
                native, option, elapsed.count()/rounds, stats().workers, event.exit.state.rax);
    session.retire(child);
    check(!stats().active_workers, "retired worker retained");
    if (!keep) return;

    // Exercise every scoped slot, including reuse of the retired context.
    std::array<unsigned, services::scoped_worker_limit> ids;
    cpu->reset_thread(child, prepare(1));
    for (unsigned i = 0; i < ids.size(); ++i) {
        ids[i] = i ? cpu->create(prepare(i+1)) : child;
        session.enqueue(ids[i]);
    }
    for (unsigned i = 0; i < ids.size(); ++i)
        waits.park(step(ids[i], i+1, 1), i+1);
    check(!session.has_runnable() && stats().active_workers == ids.size(), "parked capacity");
    waits.wake();
    for (unsigned i = 0; i < ids.size(); ++i) {
        check(waits.next(traps).thread == ids[i], "wrong worker resumed");
        waits.validate(i+1);
        cpu->set_r11(ids[i], i+100);
    }
    for (unsigned i = 0; i < ids.size(); ++i) {
        check(step(ids[i], i+1, 2).exit.state.r11 == i+100, "host write lost");
        session.retire(ids[i]);
    }
    check(!stats().active_workers && stats().workers == ids.size()+1, "slot cleanup or reuse");
}
}

int main(int argc, char** argv) {
    std::array<uint8_t,43> image;
    check(argc == 2 && std::ifstream(argv[1], std::ios::binary).read(
              reinterpret_cast<char*>(image.data()), image.size()), "missing generated fixture");
    run(image, false, "1");
    run(image, true, "0");
    run(image, true, "1");
    run(image, true, "1");
    run(image, true, "0");
}
