#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <thread>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
using Clock = std::chrono::steady_clock;
constexpr uint64_t code = 0x180000, loop = code + 2, data = code + 16384;
constexpr uint64_t iterations = 0xffffffff;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// ADD EAX,1 / SUB ECX,1 / JNZ loop. All mid-block exits must agree with
// the number of completed guest instructions, including after a handoff.
void check_loop(const Registers& r, uint64_t initial, uint64_t retired) {
    check(r.rip == loop + 3 * (retired % 3) &&
          r.rax == initial + (retired + 2) / 3 &&
          r.rcx == iterations - (retired + 1) / 3, "worker register mismatch");
}
}

int main() try {
    auto cpu = fexcore();
    enable_native_instruction_guard(*cpu);
    // MOV EDX,[RDI] precedes the loop to exercise precise memory recovery.
    constexpr uint8_t program[]{0x8b,0x17, 0x83,0xc0,1, 0x83,0xe9,1, 0x75,0xf8, 0xcc};
    cpu->map(code, 4096, 5);
    cpu->write(code, program);
    auto init = cpu->create_call({.rip=loop, .rcx=1});
    check(cpu->run(init, 16, Clock::now()+5s).reason == Reason::service, "initializer");
    const auto main = cpu->create({.rip=loop, .rax=100, .rcx=iterations});
    const auto child = cpu->create({.rip=loop, .rax=200, .rcx=iterations});
    const auto reader = cpu->create({.rip=code, .rdi=data, .rcx=1});
    const auto limit = Clock::now() + 10s;
    cpu->profile_frame(0);
    uint64_t retired = 0;
    for (auto count : {1, 1023, 1024, 1025, 17, 2}) {
        retired += count;
        for (auto id : {main, child}) {
            auto e = cpu->run(id, count, limit);
            check(e.reason == Reason::budget, "budget mismatch");
            check_loop(e.state, id == main ? 100 : 200, retired);
        }
    }
    auto stop = cpu->run(child, 100, limit, loop + 6);
    check(stop.reason == Reason::stopped, "missed checkpoint");
    retired += (5 - retired % 3) % 3;
    check_loop(stop.state, 200, retired);

    auto fault = cpu->run(reader, 16, limit);
    check(fault.reason == Reason::fault && fault.fault_address == data &&
          fault.state.rip == code && fault.state.rdx == 0, "wrong fault");
    cpu->map(data, 16384, 6);
    cpu->protect_data(data, 16384, 6);
    const auto owner = std::this_thread::get_id();
    unsigned publishes = 0;
    check(cpu->defer_gpu_writes(std::array{GpuWriteRange{data, 4}}, [&] {
        check(std::this_thread::get_id() == owner, "worker retired GPU writes");
        ++publishes;
        cpu->write(data, std::array<uint8_t,4>{1,2,3,4});
    }), "GPU fence rejected");
    auto service = cpu->run(reader, 16, limit);
    check(publishes == 1 && service.reason == Reason::service && service.trap_pc == loop + 8 &&
          service.state.rdx == 0x04030201 && service.state.rax == 1, "retry or GPU publication");
    cpu->profile_frame(1);

    auto expired = cpu->run(child, 1024, Clock::now() - 1s);
    check(expired.reason == Reason::cancelled && expired.detail == "deadline", "expired entry");
    check_loop(expired.state, 200, retired);
    auto timed = cpu->run(child, 1ull << 33, Clock::now() + 20ms);
    check(timed.reason == Reason::cancelled && timed.detail == "deadline" &&
          timed.state.rax > expired.state.rax, "watchdog failed");
    auto resumed = cpu->run(child, 3, Clock::now() + 2s);
    check(resumed.reason == Reason::budget && resumed.state.rax == timed.state.rax + 1 &&
          resumed.state.rcx == timed.state.rcx - 1 && resumed.state.rip == timed.state.rip,
          "stale timeout or lost worker state");
    std::thread cancel([&] {
        std::this_thread::sleep_for(20ms);
        cpu->cancel();
    });
    auto interrupted = cpu->run(child, 1ull << 33, Clock::now() + 2s);
    cancel.join();
    check(interrupted.reason == Reason::cancelled && interrupted.detail == "cancelled",
          "cross-thread cancellation");
    cpu.reset(); // Join sleeping workers, including the reader parked at a service.
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
