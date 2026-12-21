#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    constexpr uint64_t code = 0x180000, data = code + 8192;
    constexpr uint8_t program[]{
        0x0f,0xae,0x57,96,         // ldmxcsr [rdi+96]
        0xc5,0xfe,0x6f,0x07,       // vmovdqu ymm0,[rdi]
        0xc5,0xfe,0x6f,0x4f,32,    // vmovdqu ymm1,[rdi+32]
        0xc5,0xfe,0x6f,0x57,64,    // vmovdqu ymm2,[rdi+64]
        0xcc,
        0x83,0xc0,1,               // add eax,1
        0xc5,0xf2,0x5c,0xc2,       // vsubss, legacy guard (bit 18)
        0xc5,0xf2,0x58,0xca,       // vaddss, corrected guard (bit 16)
        0xcc,
        0x9f,                      // lahf
        0xc5,0xfe,0x7f,0x07,
        0xc5,0xfe,0x7f,0x4f,32,
        0xc5,0xfe,0x7f,0x57,64,
        0x0f,0xae,0x5f,100,        // stmxcsr [rdi+100]
        0xcc,
    };
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code,4096,5);
        cpu->map(data,4096,6);
        cpu->write(code,program);
    }
    // Keep the entry PC hot while replacing the paused guest context.
    unsigned seq = 0;
    for (auto mode : {0x1fa0u, 0x1fa4u, 0x1f84u, 0x5fa0u, 0x1fa1u}) {
        std::array<uint32_t,26> input{
            0x40800000,11,12,13,14,15,16,17,
            0x41200000,21,22,23,24,25,26,27,
            0x40000000,31,32,33,34,35,36,37,
            mode,0,
        };
        using Bytes = std::array<uint8_t,sizeof(input)>;
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(data,std::bit_cast<Bytes>(input));
        Registers regs{.rip=code, .rax=0xffffffff, .rdi=data};
        const auto a = ref->create(regs), b = trial->create(regs);
        auto compare = [&] {
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            auto x = ref->run(a,64,deadline), y = trial->run(b,64,deadline);
            if (state(x) != state(y)) throw std::runtime_error("mode handoff mismatch");
            return x;
        };
        if (compare().reason != Reason::service) throw std::runtime_error("mode setup");
        trial->profile_frame(seq++);
        const auto sample = compare();
        trial->profile_frame(seq++);
        if (mode == 0x5fa0) {
            if (sample.reason != Reason::fault || sample.detail != "unsupported_vaddss" ||
                sample.state.rip != code + 26) throw std::runtime_error("mode fault");
            continue;
        }
        if (sample.reason != Reason::service) throw std::runtime_error("mode service");
        const auto saved = compare();
        if (saved.reason != Reason::service || saved.state.rax != 0x5700)
            throw std::runtime_error("mode flags");
        Bytes left{}, right{};
        ref->read(data,left);
        trial->read(data,right);
        if (left != right || std::bit_cast<decltype(input)>(right)[25] != mode)
            throw std::runtime_error("mode lanes or MXCSR");
    }
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
