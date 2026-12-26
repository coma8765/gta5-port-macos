#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using Words = std::array<uint32_t, 8>;
using Bytes = std::array<uint8_t, 32>;
enum class Source { self, reg, memory, crossing };

void probe(Engine& cpu, uint64_t& pc, uint8_t op, bool wide, Source form,
           unsigned signs, unsigned expected, uint8_t modifier = 0) {
    constexpr uint32_t sign = 0x80000000;
    const unsigned width = wide ? 32 : 16;
    const unsigned first = op == 0x0f ? 1 : 0, last = width / 4 - 1;
    Words left{}, right{};
    // Non-sign bits, including bit 31 of each double, must not participate.
    for (unsigned i = 0; i < 8; ++i) {
        left[i] = 0x7f800001;
        right[i] = 0x7fffffff;
        if ((first && !(i & 1)) || i >= width / 4) right[i] |= sign;
    }
    left[first] |= sign;
    if (signs & 1) right[first] |= sign;
    if (signs & 2) right[last] |= sign;
    const bool fault = form == Source::crossing;
    const bool memory = fault || form == Source::memory;
    const uint8_t vex = (wide ? 0x7d : 0x79) ^ modifier;
    const uint8_t modrm = memory ? 0x0e : form == Source::self ? 0xc9 : 0xc8;
    const std::array<uint8_t, 26> bytes{
        0xc5, 0xfe, 0x6f, 0x0f,     // vmovdqu ymm1, [rdi]
        0xc5, 0xfe, 0x6f, 0x47, 32, // vmovdqu ymm0, [rdi+32]
        0xb0, 0x7f, 0x04, 2,        // 0x7f + 2 sets OF, SF, AF, PF
        0xc4, 0xe2, vex, op, modrm,
        0xc5, 0xfe, 0x7f, 0x4f, 64, // vmovdqu [rdi+64], ymm1
        0x9c, 0x58, 0xcc            // pushfq; pop rax; int3
    };
    const auto address = end - width + fault;
    cpu.write(pc, bytes);
    const auto rhs = std::bit_cast<Bytes>(right);
    cpu.write(data, std::bit_cast<Bytes>(left));
    cpu.write(data + 32, rhs);
    cpu.write(address, {rhs.data(), width - fault});
    const auto id = cpu.create({.rip=pc, .rsp=data+512, .rdi=data, .rsi=address});
    const auto result = cpu.run(id, 16, std::chrono::steady_clock::now() + 3s);
    Bytes after{};
    cpu.read(data + 64, after);
    const bool ok = fault || modifier
        ? result.reason == Reason::fault && result.state.rip == pc + 13 &&
          result.detail == (fault ? "read_unmapped" : "invalid_instruction") &&
          (!fault || result.fault_address == end)
        : result.reason == Reason::service && result.trap_pc == pc + bytes.size() - 1 &&
          (result.state.rax & 0x8d5) == expected && after == std::bit_cast<Bytes>(left);
    if (!ok) {
        std::fprintf(stderr, "op=%x vex=%x form=%d signs=%u flags=%llx expected=%x %s rip=%llx\n",
                     op, vex, int(form), signs, result.state.rax, expected, result.detail.c_str(), result.state.rip);
        throw std::runtime_error("vector flag test failed");
    }
    pc += 64;
}
}

int main(int argc, char** argv) try {
    auto cpu = argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn();
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    auto pc = code;
    for (uint8_t op : {0x0e, 0x0f}) {
        for (bool wide : {false, true}) {
            probe(*cpu, pc, op, wide, Source::self, 0, 1);
            probe(*cpu, pc, op, wide, Source::reg, 0, 0x41);
            probe(*cpu, pc, op, wide, Source::reg, 1, 1);
            probe(*cpu, pc, op, wide, Source::memory, 2, 0x40);
            probe(*cpu, pc, op, wide, Source::memory, 3, 0);
            probe(*cpu, pc, op, wide, Source::crossing, 0, 0);
            for (uint8_t invalid : {0x80, 8, 1}) // W, reserved vvvv, missing 66
                probe(*cpu, pc, op, wide, Source::reg, 0, 0, invalid);
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
