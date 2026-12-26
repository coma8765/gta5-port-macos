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

void insert_byte(bool guarded) {
    auto cpu = program({
        0xc5, 0x7e, 0x6f, 0x0f,             // vmovdqu (%rdi), %ymm9
        0xc4, 0x43, 0x31, 0x20, 0xc8, 0xff, // vpinsrb $255, %r8d, %xmm9, %xmm9
        0xc5, 0x7e, 0x7f, 0x0f,
        0xc4, 0xe3, 0x31, 0x20, 0x06, 0xa2, // vpinsrb $162, (%rsi), %xmm9, %xmm0
        0xc5, 0xfe, 0x7f, 0x47, 0x20, 0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    constexpr Words seed{0x03020100, 0x07060504, 0x0b0a0908, 0x0f0e0d0c, 1, 2, 3, 4};
    constexpr auto edge = data + page;
    cpu->write(data, std::bit_cast<Bytes>(seed));
    cpu->write(edge - 1, std::array<uint8_t, 1>{0x91});
    auto launch = [&](uint64_t src) {
        return cpu->create({.rip = code, .rdi = data, .rsi = src, .r8 = 0x12345678abcd98ef});
    };
    const auto result = run(*cpu, launch(edge - 1), 6);
    Words expected{seed[0], seed[1], seed[2], 0xef0e0d0c};
    check(result.reason == Reason::service && result.trap_pc == code + 25 &&
          output(*cpu) == expected && result.state.r8 == 0x12345678abcd98ef, "VPINSRB alias and GPR low byte");
    Bytes bytes{};
    cpu->read(data + 32, bytes);
    expected[0] = 0x03910100;
    check(std::bit_cast<Words>(bytes) == expected, "VPINSRB last readable byte");
    const auto fault = run(*cpu, launch(edge), 6);
    check(fault.reason == Reason::fault && fault.detail == "read_unmapped" &&
          fault.state.rip == code + 14 && fault.fault_address == edge, "VPINSRB read fault");
}

void insert_qword(bool guarded) {
    auto cpu = program({
        0xc5, 0x7e, 0x6f, 0x0f,             // vmovdqu (%rdi), %ymm9
        0xc5, 0xf5, 0x76, 0xc9,             // poison every destination lane
        0xc4, 0xc3, 0xb1, 0x22, 0xc8, 0xff, // vpinsrq $255, %r8, %xmm9, %xmm1
        0xc5, 0xfe, 0x7f, 0x0f,
        0xc5, 0xf5, 0x76, 0xc9,
        0xc4, 0xe3, 0xb1, 0x22, 0x0e, 0xfe, // vpinsrq $254, (%rsi), %xmm9, %xmm1
        0xc5, 0xfe, 0x7f, 0x4f, 0x20, 0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    constexpr Words seed{1, 2, 3, 4, 5, 6, 7, 8};
    constexpr auto last = data + page - 8;
    constexpr uint64_t scalar = 0x12345678abcd98ef;
    cpu->write(last, std::bit_cast<std::array<uint8_t, 8>>(uint64_t{0xfedcba9876543210}));
    for (bool crossing : {false, true}) {
        cpu->write(data, std::bit_cast<Bytes>(seed));
        const auto id = cpu->create({.rip = code, .rdi = data, .rsi = last + crossing, .r8 = scalar});
        const auto result = run(*cpu, id, 8);
        check(output(*cpu) == Words{1, 2, 0xabcd98ef, 0x12345678} && result.state.r8 == scalar,
              "VPINSRQ register merge and upper clearing");
        if (crossing) {
            check(result.reason == Reason::fault && result.detail == "read_unmapped" &&
                  result.state.rip == code + 22 && result.fault_address == last + 1, "VPINSRQ short m64");
        } else {
            Bytes bytes{};
            cpu->read(data + 32, bytes);
            check(result.reason == Reason::service && result.trap_pc == code + 33 &&
                  std::bit_cast<Words>(bytes) == Words{0x76543210, 0xfedcba98, 3, 4},
                  "VPINSRQ exact m64, source preservation and upper clearing");
        }
    }
}

void extract_word(bool guarded) {
    auto cpu = program({
        0xc5, 0x7e, 0x6f, 0x0f,             // vmovdqu (%rdi), %ymm9
        0xc4, 0xc1, 0xf9, 0xc5, 0xc1, 0xff, // vpextrw $255, %xmm9, %eax (0F, W ignored)
        0xc4, 0x43, 0x79, 0x15, 0xc8, 0xeb, // vpextrw $235, %xmm9, %r8d (0F3A)
        0xc4, 0x63, 0x79, 0x15, 0x0e, 0xfc, // vpextrw $252, %xmm9, (%rsi)
        0xc5, 0x7e, 0x7f, 0x0f, 0xcc,
    });
    if (guarded) enable_native_instruction_guard(*cpu);
    constexpr Words seed{0x03020100, 0xf7060504, 0x0b0ac908, 0x8f0e0d0c, 1, 2, 3, 4};
    auto short_vex = program({0xc5, 0xfe, 0x6f, 0x0f, 0xc5, 0xf9, 0xc5, 0xc1, 0xf9, 0xcc});
    if (guarded) enable_native_instruction_guard(*short_vex);
    short_vex->write(data, std::bit_cast<Bytes>(seed));
    const auto thread = short_vex->create({.rip = code, .rax = UINT64_MAX, .rdi = data});
    const auto extracted = run(*short_vex, thread, 3);
    check(extracted.reason == Reason::service && extracted.trap_pc == code + 9 &&
          extracted.state.rax == 0x0302, "VPEXTRW two-byte VEX");
    constexpr auto edge = data + page;
    cpu->write(data, std::bit_cast<Bytes>(seed));
    for (bool crossing : {false, true}) {
        constexpr std::array<uint8_t, 4> sentinel{1, 2, 3, 4};
        cpu->write(edge - 4, sentinel);
        const auto id = cpu->create({.rip = code, .rax = UINT64_MAX, .rdi = data,
                                     .rsi = edge - 2 + crossing, .r8 = UINT64_MAX});
        const auto result = run(*cpu, id, 6);
        check(result.state.rax == 0x8f0e && result.state.r8 == 0xf706, "VPEXTRW GPR direction and zero extension");
        std::array<uint8_t, 4> bytes{};
        cpu->read(edge - 4, bytes);
        if (crossing)
            check(result.reason == Reason::fault && result.detail == "write_unmapped" &&
                  result.state.rip == code + 16 && result.fault_address == edge - 1 &&
                  bytes == sentinel, "VPEXTRW partial store");
        else
            check(result.reason == Reason::service && result.trap_pc == code + 26 &&
                  bytes == std::array<uint8_t, 4>{1, 2, 8, 0xc9} && output(*cpu) == seed,
                  "VPEXTRW final writable word and source preservation");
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
    auto reject = [](std::initializer_list<uint8_t> bytes) {
        auto c = program(bytes);
        const auto r = run(*c, c->create({.rip = code, .rdi = data}), 2);
        check(r.reason == Reason::fault && r.detail == "invalid_instruction" &&
              r.state.rip == code, "invalid VPINSRB/VPEXTRW encoding accepted");
    };
    reject({0xc4, 0xe3, 0xf9, 0x20, 0xc1, 0, 0xcc}); // VPINSRB W=1
    reject({0xc5, 0xf9, 0xc5, 0x07, 0, 0xcc});       // 0F C5 is register-only
    reject({0xc5, 0xf1, 0xc5, 0xc1, 0, 0xcc});       // reserved vvvv
    reject({0xc4, 0xe3, 0x71, 0x15, 0xc1, 0, 0xcc});
    reject({0xc4, 0xe3, 0xf9, 0x15, 0xc1, 0, 0xcc}); // 0F3A 15 requires W=0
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
    for (bool guarded : {false, true}) {
        insert_byte(guarded);
        insert_qword(guarded);
        extract_word(guarded);
    }
    rejected();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
