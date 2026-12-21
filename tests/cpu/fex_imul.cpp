#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, stack = code + 8192, data = 0x100020000, end = data + 16384;
using Word = std::array<uint8_t, 8>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

struct Input { uint64_t value; int32_t factor; };
struct Sample {
    unsigned ref, trial;
    uint64_t trap;
    unsigned flags;
};
}

int main() {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack - 4096, 4096, 6);
        cpu->map(data, 16384, 6);
    }
    auto compare = [&](unsigned a, unsigned b, uint64_t rip, Reason why = Reason::service) {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        auto x = ref->run(a, 128, deadline), y = trial->run(b, 128, deadline);
        if (x.reason != why || x.state.rip != rip || state(x) != state(y)) {
            std::fprintf(stderr, "imul site=%llx reference=%llx trial=%llx rcx=%llx/%llx\n",
                         rip, x.state.rip, y.state.rip, x.state.rcx, y.state.rcx);
            throw std::runtime_error("multiply differential");
        }
        return y;
    };

    std::vector<Sample> samples;
    unsigned seq = 0;
    uint64_t pc = code;
    for (uint8_t op : {0x69, 0x6b, 0xaf, 0x99}) {
        const bool extend = op == 0x99;
        for (bool wide : {false, true}) {
            const uint64_t sign = 1ULL << (wide ? 63 : 31), mask = sign | (sign - 1);
            const Input inputs[]{
                {0, -1}, {1, 16}, {sign - 1, 2}, {sign, -1}, {sign, 2},
                {mask, 2}, {0x101, -3}, {0x80000001, op == 0x6b ? -128 : INT32_MIN},
            };
            for (bool memory : {false, true}) {
                if (extend && memory) continue;
                trial->profile_frame(seq++);
                unsigned n = 0;
                for (auto [value, factor] : inputs) {
                    const bool high = !extend && (n & 1);
                    // CMP ECX,1 sets AF on alternate samples. Neither SETcc
                    // consumes a flag until the multiply has defined it.
                    std::vector<uint8_t> bytes{0x83, 0xf9, 1};
                    if (wide || high) bytes.push_back(0x40 | (wide ? 8 : 0) | (high ? 5 : 0));
                    if (op == 0xaf) bytes.push_back(0x0f);
                    bytes.push_back(op);
                    if (!extend) {
                        // RAX,RDX/[RDI] or R9,R8/[R8].
                        bytes.push_back((memory ? 0 : 0xc0) | (high ? 8 : memory ? 7 : 2));
                        if (op == 0x69 || op == 0x6b)
                            for (unsigned i = 0; i < (op == 0x69 ? 4u : 1u); ++i)
                                bytes.push_back(uint8_t(uint32_t(factor) >> (8 * i)));
                    }
                    bytes.insert(bytes.end(), {0x41,0x0f,0x90,0xc3, 0x0f,0x92,0xc1}); // seto r11b; setc cl
                    const auto trap = pc + bytes.size();
                    bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc}); // int3; pushfq; pop rcx; int3
                    const auto addr = end - (wide ? 8 : 4);
                    const auto stored = std::bit_cast<Word>(value);
                    for (auto* cpu : {ref.get(), trial.get()}) {
                        cpu->write(pc, bytes);
                        if (memory) cpu->write(addr, std::span(stored).first(wide ? 8 : 4));
                    }
                    const uint64_t lhs = extend ? value : uint64_t(factor);
                    Registers input{.rip=pc, .rsp=stack, .rax=lhs, .rdi=addr,
                                    .r11=~0ULL, .rdx=value, .rcx=n & 1u, .r8=memory ? addr : value, .r9=lhs};
                    auto a = ref->create(input), b = trial->create(input);
                    auto y = compare(a, b, trap + 1);
                    unsigned flags = 0;
                    if (!extend) {
                        int64_t p64;
                        int32_t p32;
                        const bool overflow = wide ? __builtin_mul_overflow(int64_t(value), int64_t(factor), &p64)
                                                   : __builtin_mul_overflow(int32_t(value), factor, &p32);
                        const uint64_t low = (value * uint64_t(factor)) & mask;
                        if ((high ? y.state.r9 : y.state.rax) != low || (y.state.r11 & 255) != overflow ||
                            (y.state.rcx & 255) != overflow) throw std::runtime_error("IMUL result or CF/OF");
                        flags = (overflow ? 0x801 : 0) | (low & sign ? 0x80 : 0) | (!low ? 0x40 : 0) |
                                (std::popcount(uint8_t(low)) % 2 == 0 ? 4 : 0);
                    } else if (y.state.rdx != (value & sign ? mask : 0)) {
                        throw std::runtime_error("CDQ/CQO sign fill");
                    }
                    samples.push_back({a, b, trap, extend ? UINT32_MAX : flags});
                    pc += 32;
                    ++n;
                }
                trial->profile_frame(seq++);
                if (memory) {
                    // Last case uses R8 as the effective address. Neither
                    // faulting operand may modify R9 or the preceding flags.
                    for (uint64_t bad : {end, end - 1}) {
                        Registers input{.rip=pc - 32, .rsp=stack, .r8=bad, .r9=0x123456789abcdef0ULL};
                        auto y = compare(ref->create(input), trial->create(input), input.rip + 3, Reason::fault);
                        if (y.state.r9 != input.r9 || y.detail != "read_unmapped")
                            throw std::runtime_error("IMUL fault side effect");
                    }
                }
            }
        }
    }
    // PUSHFQ observes all six flags outside the native-only intervals.
    for (auto [a, b, trap, flags] : samples) {
        auto y = compare(a, b, trap + 4);
        if (flags != UINT32_MAX && (y.state.rcx & 0x8d5) != flags)
            throw std::runtime_error("IMUL CF PF AF ZF SF OF");
    }
}
