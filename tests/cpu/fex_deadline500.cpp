#include "ps5/cpu.hpp"

#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
using Clock = std::chrono::steady_clock;
constexpr uint64_t code = 0x190000, loop = code + 2, data = code + 4096;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
}

int main(int argc, char** argv) try {
    check(argc == 3, "expected scenario and budget");
    const std::string_view mode = argv[1];
    const uint64_t budget = std::stoull(argv[2]);
    auto ref = unicorn(), trial = fexcore();
    enable_native_instruction_guard(*trial);
    // A cross-page MOV EDX,[RDI] forces a single Unicorn step before
    // the linked ADD/SUB/JNZ loop. Re-entry must preserve the real phase.
    constexpr uint8_t program[]{0x8b,0x17, 0x83,0xc0,1, 0x83,0xe9,1, 0x75,0xf8, 0xcc};
    constexpr uint8_t word[]{1,2,3,4};
    const bool fallback = mode == "fallback";
    const bool fault = mode == "fault";
    auto run = [&](Engine& cpu) {
        cpu.map(code, 4096, 5);
        cpu.map(data, 8192, 6);
        cpu.write(code, program);
        cpu.write(data+4094, word);
        auto id = cpu.create({.rip=fallback || fault ? code : loop,
                              .rdi=fault ? data+8192 : data+4094, .rcx=0xffffffff});
        auto limit = mode == "expired" ? Clock::now()-1s : Clock::now()+10s;
        return cpu.run(id, budget, limit, mode == "stop" ? loop+3 : 0);
    };
    trial->profile_frame(0);
    auto expected = run(*ref);
    auto actual = run(*trial);
    trial->profile_frame(1);
    check(state(expected) == state(actual), "deadline differential");
    const auto& r = actual.state;
    if (mode == "expired") {
        check(actual.reason == Reason::cancelled && actual.detail == "deadline" &&
              r.rip == loop && !r.rax, "expired before execution");
    } else if (fault) {
        check(actual.reason == Reason::fault && actual.fault_address == data+8192 &&
              r.rip == code && !r.rax, "fault delivery");
    } else if (mode == "stop") {
        check(actual.reason == Reason::stopped && r.rip == loop+3 && r.rax == 1, "checkpoint");
    } else {
        const auto retired = budget - fallback;
        check(actual.reason == Reason::budget && r.rip == loop + 3*(retired%3) &&
              r.rax == (retired+2)/3 && r.rcx == 0xffffffff - (retired+1)/3 &&
              r.rdx == (fallback ? 0x04030201 : 0), "imprecise budget cut");
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
