#include "ps5/cpu.hpp"

#include <algorithm>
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
using Single = std::array<uint32_t, 8>;
using Half = std::array<uint16_t, 8>;
using Bytes = std::array<uint8_t, 32>;

Bytes packed(Half bits) {
    const auto low = std::bit_cast<std::array<uint8_t, 16>>(bits);
    Bytes bytes{};
    std::copy(low.begin(), low.end(), bytes.begin());
    return bytes;
}

enum class Operand { reg, memory, crossing };

struct Cases {
    Engine& cpu;
    uint64_t next = code;

    void probe(bool narrow, bool wide, Operand operand, Single single, Half half,
               uint8_t imm = 0, uint32_t mode = 0x1f80, uint32_t flags = 0,
               std::string_view rejected = {}) {
        const auto pc = next;
        next += 64;
        const bool memory = operand != Operand::reg;
        const bool crossing = operand == Operand::crossing;
        const unsigned width = wide ? 16 : 8;
        const auto address = end - width + crossing;
        std::vector<uint8_t> bytes{
            0x0f, 0xae, 0x57, 32, // ldmxcsr [rdi+32]
            0xc5, 0xfe, 0x6f, 7,  // vmovdqu ymm0, [rdi]
            0xc4, uint8_t(narrow ? 0xe3 : 0xe2), uint8_t(wide ? 0x7d : 0x79),
            uint8_t(narrow ? 0x1d : 0x13), uint8_t(memory ? 6 : 0xc0),
        };
        if (narrow) bytes.push_back(imm);
        bytes.insert(bytes.end(), {0xc5, 0xfe, 0x7f, 7, 0xcc});
        cpu.write(pc, bytes);
        auto input = narrow ? std::bit_cast<Bytes>(single) : packed(half);
        auto expected = narrow ? packed(half) : std::bit_cast<Bytes>(single);
        if (!wide) std::fill(expected.begin() + (narrow ? 8 : 16), expected.end(), 0);
        Bytes guard{};
        std::fill_n(guard.begin(), width - crossing, 0xa5);
        if (memory && !narrow) {
            std::copy_n(input.begin(), width - crossing, guard.begin());
            input.fill(0x5a);
        }
        cpu.write(data, input);
        cpu.write(data + 32, std::bit_cast<std::array<uint8_t, 4>>(mode));
        cpu.write(address, {guard.data(), width - crossing});
        const auto id = cpu.create({.rip = pc, .rdi = data, .rsi = address});
        const auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
        const auto mxcsr = cpu.jump_state(id).mxcsr;
        auto check = [&](bool ok, const char* why) {
            if (ok) return;
            std::fprintf(stderr, "F16C case %llu: %s rip=%llx mxcsr=%x\n",
                         (pc - code) / 64, result.detail.c_str(), result.state.rip, mxcsr);
            throw std::runtime_error(why);
        };
        Bytes actual{}, mem{};
        cpu.read(data, actual);
        cpu.read(address, {mem.data(), width - crossing});
        if (crossing || !rejected.empty()) {
            if (crossing) rejected = narrow ? "write_unmapped" : "read_unmapped";
            check(result.reason == Reason::fault && result.state.rip == pc + 8 &&
                  result.detail == rejected && (!crossing || result.fault_address == end) &&
                  mxcsr == mode && mem == guard, "conversion fault or partial side effect");
            return;
        }
        check(result.reason == Reason::service && result.trap_pc == pc + bytes.size() - 1,
              "conversion execution");
        check(mxcsr == (mode | flags), "conversion sticky flags");
        if (memory && narrow) {
            check(mem == expected && actual == input, "conversion store or source mutation");
        } else {
            check(actual == expected && mem == guard, "conversion result or upper bits");
        }
    }

    void rounding() {
        // Two adjacent halfway cases of each sign. Lane 4 must not raise IE.
        const Single ties{0x3f801000, 0x3f803000, 0xbf801000, 0xbf803000, 0x7f800001};
        const Half rounded[]{
            {0x3c00, 0x3c02, 0xbc00, 0xbc02}, // nearest even
            {0x3c00, 0x3c01, 0xbc01, 0xbc02}, // down
            {0x3c01, 0x3c02, 0xbc00, 0xbc01}, // up
            {0x3c00, 0x3c01, 0xbc00, 0xbc01}, // toward zero
        };
        for (uint8_t rc : {3, 0, 1, 2}) {
            probe(true, false, Operand::reg, ties, rounded[rc], rc, 0x1f84, 0x20);
            probe(true, false, Operand::reg, ties, rounded[rc], 0xfc, 0x1f80 | (rc << 13), 0x20);
        }
    }

    void formats() {
        const Single floats{0, 0x80000000, 0x33800000, 0xc0000000,
                            0x477fe000, 0x7f800000, 0xff800000, 0x7fc04000};
        const Half halves{0, 0x8000, 1, 0xc000, 0x7bff, 0x7c00, 0xfc00, 0x7e02};
        for (bool wide : {false, true}) {
            for (bool narrow : {false, true}) {
                for (auto form : {Operand::reg, Operand::memory, Operand::crossing})
                    probe(narrow, wide, form, floats, halves, 0, 0x9fc0);
            }
        }
        // Signaling NaNs are quieted, preserving sign and representable payload.
        probe(true, false, Operand::reg, {0xff802000}, {0xfe01}, 0, 0x1f80, 1);
        probe(false, false, Operand::reg, {0xffc02000}, {0xfc01}, 0, 0x1f80, 1);
        probe(true, false, Operand::reg, {0x47800000, 0xc7800000}, {0x7c00, 0xfc00}, 0, 0x1f80, 0x28);
        probe(true, false, Operand::reg, {0x47800000, 0xc7800000}, {0x7bff, 0xfbff}, 3, 0x1f80, 0x28);
        probe(true, false, Operand::reg, {0x33000000}, {0}, 0, 0x1f80, 0x30);
        probe(true, false, Operand::reg, {1}, {1}, 2, 0x1f80, 0x32);
        probe(true, false, Operand::reg, {1}, {0}, 2, 0x1fc0);
        probe(true, false, Operand::reg, {0xff802000}, {}, 0, 0x1f00, 0, "unsupported_f16c_mxcsr");
    }
};
}

int main(int argc, char** argv) try {
    auto cpu = argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn();
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    Cases cases{*cpu};
    cases.rounding();
    cases.formats();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
