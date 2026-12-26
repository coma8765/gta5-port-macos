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
constexpr uint64_t code = 0x190000, data = 0x100004000, end = data + 16384;
using Vector = std::array<uint64_t, 4>;
using State = std::array<Vector, 3>;
using Bytes = std::array<uint8_t, sizeof(State)>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
struct Case {
    const char* name;
    bool load, convert, alias;
    uint64_t address;
    uint32_t mode;
};
constexpr Case cases[]{
    {"sib", true, false, false, data + 255, 0x3f84},
    {"edge", true, false, false, end - 8, 0x1fbf},
    {"fault", true, false, false, end - 7, 0x1f80},
    {"distinct", false, true, false, data, 0x1f84},
    {"alias", false, true, true, data, 0x1fbf},
    {"directed", false, true, true, data, 0x3f84},
    {"chain", true, true, true, data + 255, 0x1f84},
};
}
int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, end - data, 6);
    }
    unsigned seq = 0;
    uint64_t pc = code;
    for (const auto& c : cases) {
        // Include signed extremes and an inexact tie, with nonzero YMMH.
        const Vector input{0x8000000001000001, 0x7ffffffffffffffd, 0x1122334455667788, 0x99aabbccddeeff00};
        State initial{{{1,2,3,4}, input, {c.mode}}};
        if (c.alias) initial[0] = input;
        const bool fault = c.load && c.address > end - 8;
        std::vector<uint8_t> bytes{
            0x0f,0xae,0x57,0x40,           // ldmxcsr [rdi+64]
            0xc5,0x7e,0x6f,0x07,           // vmovdqu ymm8,[rdi]
            0xc5,0x7e,0x6f,0x4f,0x20,      // vmovdqu ymm9,[rdi+32]
        };
        const auto entry = pc + bytes.size();
        bytes.insert(bytes.end(), {0x83,0xc0,1}); // add eax,1 seeds flags
        if (c.load) {
            // vmovsd xmm8,[r8+r9*2-8]. All three inverted extension bits clear.
            bytes.insert(bytes.end(), {0xc4,0x01,0x7b,0x10,0x44,0x48,0xf8});
        }
        if (c.convert) {
            // vcvtdq2ps xmm8,xmm8/9. The in-place chain consumes the loaded bits.
            bytes.insert(bytes.end(), {0xc4,0x41,0x78,0x5b,uint8_t(c.alias ? 0xc0 : 0xc1)});
        }
        const auto trap = pc + bytes.size();
        bytes.insert(bytes.end(), {
            0xcc,0x9f,                     // int3, lahf
            0xc5,0x7e,0x7f,0x07,
            0xc5,0x7e,0x7f,0x4f,0x20,
            0x0f,0xae,0x5f,0x40,0xcc,      // stmxcsr [rdi+64], int3
        });
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(pc, bytes);
            cpu->write(data, std::bit_cast<Bytes>(initial));
            if (c.load && !fault) cpu->write(c.address, std::bit_cast<std::array<uint8_t,8>>(input[0]));
        }
        const Registers regs{.rip=pc, .rax=0xffffffff, .rdi=data, .r8=c.address, .r9=4};
        const auto a = ref->create(regs), b = trial->create(regs);
        auto compare = [&](unsigned budget) {
            auto x = ref->run(a, budget, std::chrono::steady_clock::now() + 3s);
            auto y = trial->run(b, budget, std::chrono::steady_clock::now() + 3s);
            if (state(x) != state(y)) throw std::runtime_error(c.name);
            return x;
        };
        auto setup = compare(3);
        if (setup.reason != Reason::budget || setup.state.rip != entry) throw std::runtime_error("setup");
        trial->profile_frame(seq++);
        auto result = compare(64);
        trial->profile_frame(seq++);
        if (fault) {
            if (result.reason != Reason::fault || result.state.rip != entry + 3 ||
                result.fault_address != end || result.state.rax) throw std::runtime_error("load fault");
        } else {
            if (result.reason != Reason::service || result.trap_pc != trap) throw std::runtime_error(c.name);
            auto saved = compare(64);
            if (saved.reason != Reason::service || saved.state.rax != 0x5700) throw std::runtime_error("flags");
            Bytes left{}, right{};
            ref->read(data, left);
            trial->read(data, right);
            if (left != right) throw std::runtime_error("YMM or MXCSR differential");
            auto expected = initial;
            if (c.load) expected[0][2] = expected[0][3] = 0;
            expected[0][0] = c.convert ? 0xcf0000004b800000ULL : input[0];
            expected[0][1] = c.load ? 0 : 0x4f000000c0400000ULL;
            if (c.convert && c.mode == 0x3f84) {
                // The pinned reference owns directed rounding.
                auto actual = std::bit_cast<State>(left);
                expected[0][0] = actual[0][0];
                expected[0][1] = actual[0][1];
            }
            if (std::bit_cast<State>(right) != expected) throw std::runtime_error(c.name);
        }
        pc += 64;
    }
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
