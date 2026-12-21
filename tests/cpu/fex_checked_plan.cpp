#include "ps5/cpu.hpp"
#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main(int argc, char** argv) try {
    const std::string_view mode = argc > 1 ? argv[1] : "";
    auto ref = unicorn(), trial = fexcore();
    // MOV EAX,imm32 / ADD EAX,EDI / INT3
    std::array<uint8_t,8> program{0xb8,7,0,0,0,0x01,0xf8,0xcc};
    if (mode == "stale") program[1] = 17;
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        for (auto pc : {code, code + 16, code + 32}) cpu->write(pc, program);
    }
    auto compare = [&](uint64_t pc, unsigned value, uint64_t budget = 64) {
        Registers start{.rip=pc, .rax=~0ULL, .rdi=value};
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        auto a = ref->run(ref->create(start), budget, deadline);
        auto b = trial->run(trial->create(start), budget, deadline);
        if (state(a) != state(b) || a.reason != (budget == 1 ? Reason::budget : Reason::service) ||
            a.state.rax != program[1] + (budget == 1 ? 0u : value))
            throw std::runtime_error("checked plan differential mismatch");
    };
    trial->profile_frame(0);
    compare(code, 11);
    trial->profile_frame(1);
    if (mode == "rewrite") {
        // Replace a warmed entry before its first guest dispatch.
        program[1] = 42;
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(code + 16, program);
        compare(code + 16, 91);
        return 0;
    }
    compare(code + 16, 1);
    compare(code + 32, 2); // One visit must not be published.
    compare(code + 16, 3);
    compare(code, 4);
    compare(code, 5);
    compare(code, 6, 1);
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
