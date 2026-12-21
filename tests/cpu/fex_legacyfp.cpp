#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x120000, data = code + 8192;
using Words = std::array<uint32_t,26>;
using Bytes = std::array<uint8_t,sizeof(Words)>;

auto state(const Exit& e) {
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, e.state.rip, e.state.rax, e.state.rdi);
}

struct Form {
    uint8_t op;
    bool c4, memory;
};
constexpr Form forms[]{
    {0x5c,false,false}, {0x5e,false,false},
    {0x58,true,false}, {0x59,true,false}, {0x5c,true,false}, {0x5e,true,false},
    {0x58,false,true}, {0x59,false,true}, {0x5c,false,true}, {0x5e,false,true},
    {0x58,true,true}, {0x59,true,true}, {0x5c,true,true}, {0x5e,true,true},
};

std::vector<uint8_t> program(Form f) {
    std::vector<uint8_t> bytes{
        0x0f,0xae,0x57,0x60,       // ldmxcsr [rdi+96]
        0x83,0xc0,1,               // add eax,1
        0xc5,0xfe,0x6f,0x07,       // vmovdqu ymm0,[rdi]
        0xc5,0xfe,0x6f,0x4f,32,    // vmovdqu ymm1,[rdi+32]
        0xc5,0xfe,0x6f,0x57,64,    // vmovdqu ymm2,[rdi+64]
    };
    // Only the C5 register divide must alias the old destination.
    if (f.c4) bytes.insert(bytes.end(), {0xc4,0xe1,0x72});
    else bytes.insert(bytes.end(), {0xc5,uint8_t(f.op == 0x5e && !f.memory ? 0xfa : 0xf2)});
    bytes.push_back(f.op);
    if (f.memory) bytes.insert(bytes.end(), {0x47,64});
    else bytes.push_back(0xc2);
    bytes.insert(bytes.end(), {
        0xc5,0xfe,0x7f,0x07,       // vmovdqu [rdi],ymm0
        0xc5,0xfe,0x7f,0x4f,32,    // vmovdqu [rdi+32],ymm1
        0xc5,0xfe,0x7f,0x57,64,    // vmovdqu [rdi+64],ymm2
        0xcc,                     // end the native sample
        0x9f,                     // lahf
        0x0f,0xae,0x5f,100,       // stmxcsr [rdi+100]
        0xcc,
    });
    return bytes;
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code,4096,5);
        cpu->map(data,4096,6);
        for (unsigned i = 0; i < std::size(forms); ++i) cpu->write(code + i * 64,program(forms[i]));
    }
    unsigned frame = 0;
    for (unsigned i = 0; i < std::size(forms); ++i) {
        const auto f = forms[i];
        const auto pc = code + i * 64;
        const bool corrected = f.op == 0x5c || (f.memory && (f.op == 0x58 || f.op == 0x59));
        auto compare = [&](uint32_t a, uint32_t b, uint32_t mode, unsigned offset, bool profile) {
            Words initial{
                a,11,12,13,14,15,16,17,
                0x41200000,21,22,23,24,25,26,27, // VEX.vvvv selects XMM1 = 10
                b,31,32,33,34,35,36,37,
                mode,0,
            };
            auto run = [&](Engine& cpu) {
                const auto ptr = data + offset;
                cpu.write(ptr,std::bit_cast<Bytes>(initial));
                const auto id = cpu.create({.rip=pc, .rax=0xffffffffu, .rdi=ptr});
                const auto deadline = std::chrono::steady_clock::now() + 5s;
                const auto start = cpu.run(id,1,deadline);
                if (start.reason != Reason::budget || start.state.rip != pc + 4)
                    throw std::runtime_error("legacy FP setup");
                if (profile && &cpu == trial.get()) cpu.profile_frame(frame++);
                const auto sample = cpu.run(id,128,deadline);
                if (profile && &cpu == trial.get()) cpu.profile_frame(frame++);
                if (corrected && mode == 0x5f80) {
                    const auto op = pc + 4 + 3 + 4 + 5 + 5;
                    if (sample.reason != Reason::fault || sample.state.rip != op ||
                        sample.detail != (f.op == 0x58 ? "unsupported_vaddss" : f.op == 0x59 ? "unsupported_vmulss" : "unsupported_vsubss"))
                        throw std::runtime_error("VEX single rounding mode");
                    Bytes saved{};
                    cpu.read(ptr,saved);
                    if (saved != std::bit_cast<Bytes>(initial))
                        throw std::runtime_error("VEX single fault changed output");
                    return std::pair{sample,initial};
                }
                if (sample.reason != Reason::service || sample.state.rip != pc + program(f).size() - 6)
                    throw std::runtime_error("legacy FP service " + std::to_string(i));
                const auto end = cpu.run(id,64,deadline);
                if (end.reason != Reason::service || end.state.rax != 0x5700)
                    throw std::runtime_error("legacy FP flags");
                Bytes saved{};
                cpu.read(ptr,saved);
                return std::pair{end,std::bit_cast<Words>(saved)};
            };
            const auto x = run(*ref), y = run(*trial);
            if (state(x.first) != state(y.first) || x.second != y.second)
                throw std::runtime_error("legacy FP differential " + std::to_string(i));
            if (profile) {
                auto expected = initial;
                // Legacy forms use 1 op 3, including inexact 1/3 with precision clear.
                expected[0] = f.op == 0x58 ? 0x40800000 : f.op == 0x59 ? 0x40400000 :
                              f.op == 0x5c ? 0xc0000000 : 0x3eaaaaab;
                if (corrected) {
                    // Both C4 and C5 use XMM1 (10) as the left operand.
                    expected[0] = f.op == 0x58 ? 0x41500000 : f.op == 0x59 ? 0x41f00000 : 0x40e00000;
                    for (unsigned j = 1; j < 4; ++j) expected[j] = initial[8 + j];
                    for (unsigned j = 4; j < 8; ++j) expected[j] = 0;
                }
                expected[25] = mode;
                if (expected != y.second) throw std::runtime_error("legacy FP lanes or MXCSR " + std::to_string(i));
            }
        };
        compare(0x3f800000,0x40400000,corrected ? 0x1fa4 : 0x1f84,f.memory ? 1 : 0,true);
        compare(0x80000000,0x40000000,0x1fa0,0,false);
        compare(0x3f800001,0x3f800001,0x1f80,0,false);
        compare(0x3f800001,0x33000000,0x5f80,0,false);
        compare(0x7f800001,0x7fc12345,0x1f80,0,false);
        compare(0x7f800000,0,0x1f80,0,false);
        compare(1,0x40000000,0x1f80,0,false);
        if (f.op == 0x5e) compare(0x3f800000,0x80000000,0x1f80,0,false);
    }
} catch (const std::runtime_error& error) {
    if (std::string(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
