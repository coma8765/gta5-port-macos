#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <initializer_list>
#include <stdexcept>
#include <string_view>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x100000, page = 4096, data = code + page;
using Words = std::array<uint32_t, 8>;
using Bytes = std::array<uint8_t, 32>;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

auto program(std::initializer_list<uint8_t> bytes) {
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->write(code, {bytes.begin(), bytes.size()});
    cpu->map(data, page, 6);
    return cpu;
}

Exit run(Engine& cpu, unsigned id, uint64_t budget) {
    return cpu.run(id, budget, std::chrono::steady_clock::now() + 1s);
}

Words output(Engine& cpu) {
    Bytes bytes{};
    cpu.read(data, bytes);
    return std::bit_cast<Words>(bytes);
}

void broadcast_ss() {
    auto cpu = program({
        0xc5, 0xfd, 0x76, 0xc0,                         // vpcmpeqd %ymm0, %ymm0, %ymm0
        0xc4, 0xe2, 0x79, 0x18, 0x05, 0xef, 0x1f, 0, 0, // vbroadcastss 8175(%rip), %xmm0
        0xc5, 0xfe, 0x7f, 0x07,                         // vmovdqu %ymm0, (%rdi)
        0xcc,
    });
    // A signaling NaN must retain every bit. Only four bytes are readable.
    constexpr uint32_t word = 0x7f800123;
    cpu->write(data + page - 4, std::bit_cast<std::array<uint8_t, 4>>(word));
    auto id = cpu->create({.rip = code, .rdi = data});
    auto result = run(*cpu, id, 2);
    check(result.reason == Reason::budget && result.state.rip == code + 13, "broadcast length");
    check(run(*cpu, id, 2).reason == Reason::service &&
          output(*cpu) == Words{word, word, word, word}, "VBROADCASTSS bits or upper lanes");
}

void broadcast_register() {
    auto cpu = program({
        0xc5, 0x7e, 0x6f, 0x0a,       // vmovdqu (%rdx), %ymm9
        0xc4, 0x42, 0x79, 0x58, 0xc9, // vpbroadcastd %xmm9, %xmm9
        0xc5, 0x7e, 0x7f, 0x0f,       // vmovdqu %ymm9, (%rdi)
        0xcc,
    });
    constexpr uint32_t word = 0x80001234;
    cpu->write(data + 64, std::bit_cast<Bytes>(Words{word, 1, 2, 3, 4, 5, 6, 7}));
    auto id = cpu->create({.rip = code, .rdi = data, .rdx = data + 64});
    check(run(*cpu, id, 4).reason == Reason::service &&
          output(*cpu) == Words{word, word, word, word}, "VPBROADCASTD register alias");
}

void broadcast_small(uint8_t opcode, bool wide) {
    const uint8_t vex = wide ? 0x7d : 0x79;
    const bool word = opcode == 0x79;
    const auto last = data + page - (word ? 2 : 1);
    const auto repeated = [wide](uint32_t x) {
        return wide ? Words{x, x, x, x, x, x, x, x} : Words{x, x, x, x};
    };
    for (bool guarded : {false, true}) {
        auto cpu = program({
            0xc5, 0x7e, 0x6f, 0x0a,       // vmovdqu (%rdx), %ymm9
            0xc4, 0x42, vex, opcode, 0xc9, // broadcast low byte/word of xmm9 into itself
            0xc5, 0x7e, 0x7f, 0x0f,
            0xc5, 0x7e, 0x6f, 0x0a,       // reseed upper lanes
            0xc4, 0x62, vex, opcode, 0x0e, // broadcast (%rsi) into xmm9/ymm9
            0xc5, 0x7e, 0x7f, 0x0f,
            0xcc,
        });
        if (guarded) enable_native_instruction_guard(*cpu);
        cpu->write(data + 64, std::bit_cast<Bytes>(Words{0xabcd92e5, 1, 2, 3, 4, 5, 6, 7}));
        cpu->write(data + page - 2, std::array<uint8_t, 2>{0x13, 0xb7});
        const auto id = cpu->create({.rip = code, .rdi = data, .rsi = last, .rdx = data + 64});
        const auto first = run(*cpu, id, 3);
        check(first.reason == Reason::budget && first.state.rip == code + 13 &&
              output(*cpu) == repeated(word ? 0x92e592e5 : 0xe5e5e5e5), "VPBROADCASTB/W register alias");
        const auto last_step = run(*cpu, id, 4);
        check(last_step.reason == Reason::service && last_step.trap_pc == code + 26 &&
              output(*cpu) == repeated(word ? 0xb713b713 : 0xb7b7b7b7), "VPBROADCASTB/W memory width");
    }
    auto crossing = program({0xc4, 0xe2, vex, opcode, 0x06, 0xcc});
    const auto id = crossing->create({.rip = code, .rsi = last + 1});
    const auto fault = run(*crossing, id, 2);
    check(fault.reason == Reason::fault && fault.detail == "read_unmapped" &&
          fault.state.rip == code && fault.fault_address == last + 1, "VPBROADCASTB/W read fault");
    for (uint8_t bad : {uint8_t(vex ^ 8), uint8_t(vex | 0x80)}) {
        auto reserved = program({0xc4, 0xe2, bad, opcode, 0xc1, 0xcc});
        const auto result = run(*reserved, reserved->create({.rip = code}), 2);
        check(result.reason == Reason::fault && result.detail == "invalid_instruction" &&
              result.state.rip == code, "VPBROADCASTB/W reserved vvvv or W");
    }
}

void blend_register(bool wide) {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x02,             // vmovdqu (%rdx), %ymm0
        0xc5, 0xfe, 0x6f, 0x4a, 0x20,       // vmovdqu 32(%rdx), %ymm1
        0xc5, 0x7e, 0x6f, 0x4a, 0x40,       // vmovdqu 64(%rdx), %ymm9
        0xc4, 0x63, uint8_t(wide ? 0x7d : 0x79), 0x4a, 0xc9, 0x9f, // vblendvps %xmm9, %xmm1, %xmm0, %xmm9
        0xc5, 0x7e, 0x7f, 0x0f,             // vmovdqu %ymm9, (%rdi)
        0xcc,
    });
    cpu->write(data + 64, std::bit_cast<Bytes>(Words{1, 2, 3, 4, 5, 6, 7, 8}));
    cpu->write(data + 96, std::bit_cast<Bytes>(Words{9, 10, 11, 12, 13, 14, 15, 16}));
    cpu->write(data + 128, std::bit_cast<Bytes>(Words{0, 0x80000000, 0x7fffffff, UINT32_MAX, UINT32_MAX, 2, 0x80000000, 4}));
    auto id = cpu->create({.rip = code, .rdi = data, .rdx = data + 64});
    check(run(*cpu, id, 6).reason == Reason::service &&
          output(*cpu) == (wide ? Words{1, 10, 3, 12, 13, 6, 15, 8} : Words{1, 10, 3, 12}), "VBLENDVPS mask sign, alias or upper lanes");
}

void rejected() {
    // The last operand byte is outside mapped memory.
    auto cpu = program({0xc4, 0xe2, 0x79, 0x18, 0x05, 0xf4, 0x1f, 0, 0, 0xcc});
    auto id = cpu->create({.rip = code});
    const auto result = run(*cpu, id, 2);
    check(result.reason == Reason::fault && result.state.rip == code &&
          result.detail == "read_unmapped" && result.fault_address == data + page - 3,
          "VBROADCASTSS crossed mapping");
    auto reserved = program({0xc4, 0xe2, 0x71, 0x58, 0xc1, 0xcc}); // invalid vvvv
    id = reserved->create({.rip = code});
    const auto invalid = run(*reserved, id, 2);
    check(invalid.reason == Reason::fault && invalid.detail == "invalid_instruction" &&
          invalid.state.rip == code, "reserved VPBROADCASTD encoding accepted");
}
}

int main() try {
    broadcast_ss();
    broadcast_register();
    for (bool wide : {false, true}) {
        broadcast_small(0x78, wide);
        broadcast_small(0x79, wide);
    }
    blend_register(false);
    blend_register(true);
    rejected();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
