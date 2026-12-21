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
    blend_register(false);
    blend_register(true);
    rejected();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
