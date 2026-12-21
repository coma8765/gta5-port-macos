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
constexpr uint64_t code = 0x190000, body = code + 512, branch = body + 128, load = branch + 128;
constexpr uint64_t mixed = load + 128;
constexpr uint64_t data = code + 4096, missing = data + 8192;
using Lane = std::array<uint32_t, 8>;
using State = std::array<Lane, 4>;
using Bytes = std::array<uint8_t, sizeof(State)>;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    enable_native_instruction_guard(*trial);
    // Each suffix has its own setup stub. A budget boundary after the JMP
    // makes even a previously compiled interior address a fresh entry.
    constexpr unsigned offsets[]{0,3,7,11,16,18,22,26};
    constexpr uint64_t starts[]{body, body+3, body+7, body+11, body+16, body+18, body+22, branch, load, mixed};
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
        for (unsigned i = 0; i < std::size(starts); ++i) {
            std::vector<uint8_t> setup{
                0x0f,0xae,0x57,0x60,                   // ldmxcsr
                0xc5,0xfe,0x6f,0x07, 0xc5,0xfe,0x6f,0x4f,0x20,
                0xc5,0xfe,0x6f,0x57,0x40, 0xe9,
            };
            const auto pc = code + i*32;
            uint32_t delta = starts[i] - (pc + setup.size() + 4);
            for (unsigned j = 0; j < 4; ++j) setup.push_back(delta >> (8*j));
            cpu->write(pc, setup);
        }
        auto install = [&](uint64_t pc, std::vector<uint8_t> block) {
            block.insert(block.end(), {
                0xcc,                                  // isolate retirement from observation
                0xc5,0xfe,0x7f,0x07, 0xc5,0xfe,0x7f,0x4f,0x20,
                0xc5,0xfe,0x7f,0x57,0x40, 0x0f,0xae,0x5f,0x60,0xcc,
            });
            cpu->write(pc, block);
        };
        install(body, {
            0x83,0xe8,2,                               // sub eax,2 (CF=1)
            0xc5,0xf2,0x58,0xc2,                       // vaddss xmm0,xmm1,xmm2
            0xc5,0xf2,0x59,0xc2,                       // vmulss xmm0,xmm1,xmm2
            0xc4,0xe2,0x71,0xa9,0xc2,                  // vfmadd213ss xmm0,xmm1,xmm2
            0x11,0xc2,                                 // adc edx,eax
            0xc5,0xf4,0x57,0xc2,                       // vxorps ymm0,ymm1,ymm2
            0xc5,0xfc,0x57,0xca,                       // vxorps ymm1,ymm0,ymm2
        });
        install(branch, {
            0x85,0xf6,0x74,4,                          // skip only producer on one path
            0xc5,0xf2,0x58,0xc2,
            0xc4,0xe2,0x71,0xa9,0xc2,
        });
        // The SSE mode fact (bit 18) plus dirty xmm0 still cannot
        // satisfy the corrected VSUBSS precision requirement (bit 16).
        install(mixed, {
            0xc5,0xf2,0x5e,0x07,                       // divss xmm0,[rdi]
            0xc5,0xfa,0x5c,0xc0,                       // vsubss xmm0,xmm0,xmm0
        });
        install(load, {
            0x83,0xe8,2,0xc5,0xf2,0x58,0xc2,
            0x8b,0x0e,                                 // cold mov ecx,[rsi] between writes
            0xc4,0xe2,0x71,0xa9,0xc2,0x11,0xc2,
        });
    }

    unsigned frame = 0;
    auto probe = [&](unsigned index, unsigned cut, bool stop, uint64_t address, bool fault, uint32_t mode) {
        const unsigned seed = frame + 1;
        State initial{{{0x40000000, seed,3,4,5,6,7,8}, {0x40400000,11,seed,13,14,15,16,17},
                       {std::bit_cast<uint32_t>(float(seed)),21,22,23,24,25,26,27}, {mode}}};
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(data, std::bit_cast<Bytes>(initial));
        const Registers regs{.rip=code+32*index, .rax=1, .rdi=data, .rsi=address, .rdx=42};
        const auto a = ref->create(regs), b = trial->create(regs);
        auto compare = [&](unsigned budget, Reason reason, uint64_t rip, uint64_t breakpoint = 0) {
            auto deadline = std::chrono::steady_clock::now() + 5s;
            auto x = ref->run(a, budget, deadline, breakpoint);
            auto y = trial->run(b, budget, deadline, breakpoint);
            if (x.reason != reason || x.state.rip != rip || state(x) != state(y)) {
                std::fprintf(stderr, "case %u cut %u at %llx/%llx expected %llx\n",
                             index, cut, x.state.rip, y.state.rip, rip);
                throw std::runtime_error("vector proof exit");
            }
            for (unsigned j : {0u, 1u})
                check(std::bit_cast<uint64_t>(ref->double_arg(a,j)) ==
                      std::bit_cast<uint64_t>(trial->double_arg(b,j)), "dirty lane at exit");
            return x;
        };
        compare(5, Reason::budget, starts[index]);
        const auto trap = index == 9 ? mixed+8 : index == 8 ? load+16 : index == 7 ? branch+13 : body+26;
        trial->profile_frame(frame++);
        if (cut) {
            const auto site = body + offsets[cut];
            compare(stop ? 64 : cut, stop ? Reason::stopped : Reason::budget, site, stop ? site : 0);
            trial->profile_frame(frame++);
        }
        if (fault) {
            auto x = compare(64, Reason::fault, load+7);
            check(x.fault_address == missing && x.state.rcx == 0, "wrong load fault");
            trial->profile_frame(frame++);
            for (auto* cpu : {ref.get(), trial.get()}) {
                cpu->map(missing, 4096, 6);
                cpu->write(missing, std::array<uint8_t,4>{13});
            }
        }
        auto result = compare(64, Reason::service, trap+1);
        trial->profile_frame(frame++);
        if (index == 0 || index == 8)
            check(result.state.rdx == 42 && result.state.rax == 0xffffffff, "carry or replay");
        if (index == 8) check(result.state.rcx == 13, "cold refill value");
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(data, Bytes{});
        compare(64, Reason::service, trap+20);
        Bytes left{}, right{};
        ref->read(data, left);
        trial->read(data, right);
        check(left == right, "YMM or MXCSR mismatch");
        auto actual = std::bit_cast<State>(right);
        check(actual[2] == initial[2] && actual[3] == initial[3], "source or MXCSR clobbered");
    };
    for (bool stop : {false, true})
        for (unsigned i = 1; i <= 7; ++i) probe(0, i, stop, 0, false, 0x1fa4);
    for (unsigned i = 0; i < 7; ++i) probe(i, 0, false, 0, false, 0x1fa4);
    probe(3, 0, false, 0, false, 0x1f84); // new MXCSR requires FP-mode fallback
    for (unsigned path : {1,0,1,0}) probe(7, 0, false, path, false, 0x1fa4);
    probe(8, 0, false, missing, true, 0x1fa4);
    probe(8, 0, false, missing, false, 0x1fa4);
    probe(9, 0, false, 0, false, 0x1fa4);
    probe(9, 0, false, 0, false, 0x1f84);
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
