#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp,
                    r.rax, r.rdi, r.rdx, r.rcx, r.r11);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    enable_native_instruction_guard(*trial);
    constexpr uint64_t code = 0x190000, data = code + 4096;
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
    }
    unsigned seq = 0;
    uint64_t pc = code;
    for (bool wide : {false, true}) {
        for (bool memory : {false, true}) {
            // Seed CF and AF before TEST, then observe carry, parity and
            // the exported flags on both sides of an interior cut.
            std::vector<uint8_t> bytes{0x83,0xf9,1};
            if (wide) bytes.push_back(0x48);
            if (memory) bytes.insert(bytes.end(), {0xf7,0x07,0x11,0,0,0x80});
            else bytes.insert(bytes.end(), {0x85,0xc0});
            const auto boundary = pc + bytes.size();
            bytes.insert(bytes.end(), {0x0f,0x92,0xc2, 0x0f,0x9a,0xc1, 0xcc,0x9c,0x41,0x5b,0xcc});
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
            for (uint64_t value : {0ULL, 1ULL, 0x10ULL, 0x11ULL, 0x80000000ULL,
                                   0x8000000000000000ULL, 0xffffffff00000011ULL}) {
                const Registers regs{.rip=pc, .rsp=data+4096, .rax=value, .rdi=data+63};
                for (auto* cpu : {ref.get(), trial.get()})
                    cpu->write(data+63, std::bit_cast<std::array<uint8_t,8>>(value));
                for (bool cut : {false, true}) {
                    auto a = ref->create(regs), b = trial->create(regs);
                    auto compare = [&](unsigned budget, Reason reason, uint64_t rip) {
                        auto until = std::chrono::steady_clock::now() + 3s;
                        auto x = ref->run(a, budget, until), y = trial->run(b, budget, until);
                        if (state(x) != state(y) || x.reason != reason || x.state.rip != rip)
                            throw std::runtime_error("TEST flag or exit mismatch");
                    };
                    trial->profile_frame(seq++);
                    if (cut) compare(2, Reason::budget, boundary);
                    compare(4 - 2 * cut, Reason::budget, boundary+6);
                    trial->profile_frame(seq++);
                    compare(64, Reason::service, boundary+7);
                    compare(64, Reason::service, pc+bytes.size());
                }
            }
            pc += 64;
        }
    }
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
