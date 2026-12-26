#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using Lanes = std::array<uint64_t, 4>;
using Bytes = std::array<uint8_t, 32>;
constexpr auto bits(double x) { return std::bit_cast<uint64_t>(x); }
constexpr uint64_t sign = 1ULL << 63, tiny = 1ULL << 52;
constexpr uint32_t scoped = 0x9fc0;

struct Cases {
    Engine& cpu;
    uint64_t next = code;

    void probe(std::vector<uint8_t> op, Lanes a, Lanes b, uint32_t mode,
               Lanes expected, uint32_t flags, uint64_t rax = UINT64_MAX, uint64_t rcx = 0,
               std::string_view fault = {}) {
        const auto pc = next;
        next += 64;
        const auto address = end - 8 + (fault == "read_unmapped");
        std::vector<uint8_t> bytes{
            0x0f, 0xae, 0x57, 64,        // ldmxcsr [rdi+64]
            0xc5, 0xfe, 0x6f, 7,         // vmovdqu ymm0, [rdi]
            0xc5, 0xfe, 0x6f, 0x4f, 32,  // vmovdqu ymm1, [rdi+32]
        };
        const auto entry = pc + bytes.size();
        bytes.insert(bytes.end(), op.begin(), op.end());
        bytes.insert(bytes.end(), {0xc5, 0xfe, 0x7f, 7, 0xcc});
        cpu.write(pc, bytes);
        cpu.write(data, std::bit_cast<Bytes>(a));
        cpu.write(data + 32, std::bit_cast<Bytes>(b));
        cpu.write(data + 64, std::bit_cast<std::array<uint8_t,4>>(mode));
        if (address == end - 8) cpu.write(address, std::bit_cast<std::array<uint8_t,8>>(b[0]));
        const auto id = cpu.create({.rip = pc, .rax = UINT64_MAX, .rdi = data, .rsi = address});
        const auto result = cpu.run(id, 16, std::chrono::steady_clock::now() + 3s);
        const auto mxcsr = cpu.jump_state(id).mxcsr;
        Bytes output{};
        cpu.read(data, output);
        const bool ok = fault.empty()
            ? result.reason == Reason::service && result.trap_pc == pc + bytes.size() - 1
            : result.reason == Reason::fault && result.detail == fault && result.state.rip == entry &&
              (fault != "read_unmapped" || result.fault_address == address);
        if (ok && std::bit_cast<Lanes>(output) == expected && mxcsr == (mode | flags) &&
            result.state.rax == rax && result.state.rcx == rcx) return;
        std::fprintf(stderr, "case=%llu %s rip=%llx mxcsr=%x rax=%llx rcx=%llx\n",
                     (pc-code)/64, result.detail.c_str(), result.state.rip, mxcsr,
                     result.state.rax, result.state.rcx);
        throw std::runtime_error("scoped binary64 state");
    }

    void arithmetic() {
        probe({0xc5,0xfb,0x59,0x06}, {bits(2.5),11,12,13}, {bits(1.5)},
              0x9fa0, {bits(3.75),11}, 0);
        probe({
            0xc5,0xfb,0x59,0x06,      // vmulsd xmm0, xmm0, [rsi]
            0xc5,0xfb,0x2c,0xc0,      // vcvttsd2si eax, xmm0
            0xc5,0xfb,0x5c,0xc1,      // vsubsd xmm0, xmm0, xmm1
            0xc4,0xe1,0xfb,0x2c,0xc8, // vcvttsd2si rcx, xmm0
        }, {bits(2.5),11,12,13}, {bits(1.5)}, scoped | 4, {bits(2.25),11}, 0x20, 3, 2);
        // DAZ retains the sign. FTZ raises underflow and precision even for an exact subnormal.
        probe({0xc5,0xfb,0x59,0xc1}, {sign|1,2,3,4}, {bits(2)}, 0x1fc0, {sign,2}, 0);
        probe({0xc5,0xfb,0x58,0xc1}, {sign|1,2,3,4}, {sign}, scoped, {sign,2}, 0);
        probe({0xc5,0xfb,0x5c,0xc1}, {tiny,2,3,4}, {tiny+1}, scoped, {sign,2}, 0x30);
        probe({0xc5,0xfb,0x5e,0xc1}, {tiny,2,3,4}, {bits(2)}, 0x9f80, {0,2}, 0x30);
        probe({0xc5,0xfd,0x59,0xc1}, {tiny,sign|1,bits(2),bits(3)},
              {bits(0.5),bits(1),bits(5),bits(6)}, scoped, {0,sign,bits(10),bits(18)}, 0x30);
        probe({0xc5,0xf9,0x5a,0xc0}, {bits(0x1p-140),sign|1,3,4}, {}, scoped, {sign}, 0x30);
        probe({0xc5,0xfb,0x59,0x06}, {bits(2)}, {bits(3)}, 0x3fc0, {bits(2)}, 0,
              UINT64_MAX, 0, "unsupported_double_mxcsr");
    }

    void truncate() {
        const std::vector<uint8_t> reg32{0xc5,0xfb,0x2c,0xc0}, mem32{0xc5,0xfb,0x2c,0x06};
        const std::vector<uint8_t> reg64{0xc4,0xe1,0xfb,0x2c,0xc0}, mem64{0xc4,0xe1,0xfb,0x2c,0x06};
        for (unsigned mode : {0x1f80,0x3f80,0x5f80,0x7f80}) {
            const Lanes source{bits(-2.75),11,12,13};
            probe(reg32, source, {}, mode, source, 0x20, 0xfffffffe);
            probe(mem64, {}, source, mode, {}, 0x20, UINT64_MAX-1);
        }
        probe(mem32, {}, {bits(0x1p31)}, 0x1f80, {}, 1, 0x80000000);
        probe(mem64, {}, {bits(0x1p63)}, 0x1fa0, {}, 1, sign);
        probe(reg32, {bits(3)}, {}, 0x1f80, {bits(3)}, 0, 3);
        probe(mem32, {}, {bits(0x1p31)}, scoped, {}, 1, 0x80000000);
        probe(mem32, {}, {bits(-0x1p31)}, scoped, {}, 0, 0x80000000);
        probe(mem64, {}, {bits(-0x1p63)}, scoped, {}, 0, sign);
        probe(mem64, {}, {bits(0x1p63)}, scoped, {}, 1, sign);
        probe(reg64, {0x7ff8000000000001}, {}, scoped, {0x7ff8000000000001}, 1, sign);
        probe(reg64, {sign|1}, {}, scoped, {sign|1}, 0, 0);
        probe(mem32, {}, {1}, 0x1f80, {}, 0x20, 0);
        probe(mem64, {}, {}, scoped, {}, 0, UINT64_MAX, 0, "read_unmapped");
        probe(mem32, {}, {bits(3.5)}, 0x0f80, {}, 0, UINT64_MAX, 0, "unsupported_double_mxcsr");
    }
};
}

int main(int argc, char** argv) try {
    auto cpu = argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn();
    enable_scoped_vdivss(*cpu);
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    Cases cases{*cpu};
    cases.arithmetic();
    cases.truncate();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
