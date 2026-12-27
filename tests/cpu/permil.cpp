#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using Words = std::array<uint32_t, 8>;
using Bytes = std::array<uint8_t, 32>;
using Floats = std::array<float, 8>;
enum class Source { relative, reg, crossing, reserved_w };

// VPERM2I128 and VPERM2F128 select whole 128-bit lanes without interpreting
// their contents. Include the destination aliasing either input.
void permute_halves(Engine& cpu, uint64_t& pc, uint8_t opcode) {
    using Lane = std::array<uint64_t, 2>;
    using Pair = std::array<Lane, 2>;
    constexpr Lane a{1, 2}, b{3, 4}, c{5, 6}, d{7, 0x7ff0000000000001ull}, zero{};
    constexpr Pair left{a, b}, right{c, d};
    auto run = [&](uint8_t mask, Pair expected, uint8_t dst, Source form, uint8_t vex = 0x75) {
        const bool fault = form == Source::crossing;
        const bool reg = form == Source::reg;
        const auto address = end - sizeof(Pair) + fault;
        std::vector<uint8_t> bytes{
            0xc5, 0xfe, 0x6f, 0x0f,     // vmovdqu ymm1, [rdi]
            0xc5, 0xfe, 0x6f, 0x47, 32, // vmovdqu ymm0, [rdi+32]
            0xc4, 0xe3, vex, opcode, uint8_t(dst * 8 + (reg ? 0xc0 : 5))
        };
        if (!reg) {
            const uint32_t disp = address - (pc + bytes.size() + 5); // disp32 and imm8
            for (unsigned i = 0; i < 4; ++i) bytes.push_back(disp >> (8 * i));
        }
        bytes.insert(bytes.end(), {mask, 0xc5, 0xfe, 0x7f, uint8_t(dst * 8 + 7), 0xcc});
        cpu.write(pc, bytes);
        cpu.write(data, std::bit_cast<Bytes>(left));
        const auto rhs = std::bit_cast<Bytes>(right);
        cpu.write(data + 32, rhs);
        cpu.write(address, {rhs.data(), rhs.size() - fault});
        const auto id = cpu.create({.rip = pc, .rdi = data});
        const auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
        Bytes output{};
        cpu.read(data, output);
        const bool ok = fault || vex != 0x75
            ? result.reason == Reason::fault && result.state.rip == pc + 9 &&
              result.detail == (fault ? "read_unmapped" : "invalid_instruction") &&
              (!fault || result.fault_address == end) && output == std::bit_cast<Bytes>(left)
            : result.reason == Reason::service && result.trap_pc == pc + bytes.size() - 1 &&
              std::bit_cast<Pair>(output) == expected;
        if (!ok) {
            std::fprintf(stderr, "opcode=%x mask=%x vex=%x form=%d %s rip=%llx\n",
                         opcode, mask, vex, int(form), result.detail.c_str(), result.state.rip);
            throw std::runtime_error("128-bit lane permutation");
        }
        pc += 64;
    };
    run(0x31, {b, d}, 6, Source::reg);
    run(0x02, {c, a}, 1, Source::reg);
    run(0x13, {d, b}, 0, Source::reg);
    run(0x64, {a, c}, 1, Source::relative); // ignored immediate bits 2 and 6
    run(0x28, {zero, c}, 0, Source::reg);
    run(0x83, {d, zero}, 1, Source::relative);
    run(0xff, {zero, zero}, 6, Source::reg);
    run(0x88, {}, 1, Source::crossing); // zeroing both lanes still reads m256
    run(0x31, {}, 6, Source::reg, 0x71); // L=0
    run(0x31, {}, 6, Source::reg, 0xf5); // W=1
    run(0x31, {}, 6, Source::reg, 0x74); // missing mandatory 66
}

void horizontal_status(Engine& cpu) {
    enable_scoped_vdivss(cpu);
    cpu.map(code, 4096, 5);
    cpu.map(data, 4096, 6);
    auto pc = code;
    auto run = [&](bool wide, Words left, Words right, uint32_t mode, Words expected, uint32_t flags) {
        const std::vector<uint8_t> bytes{
            0xc5,0xfe,0x6f,0x17,               // vmovdqu ymm2,[rdi]
            0xc5,0xfe,0x6f,0x4f,32,            // vmovdqu ymm1,[rdi+32]
            0x0f,0xae,0x57,64,                 // ldmxcsr [rdi+64]
            0xc5,uint8_t(wide ? 0xef : 0xeb),0x7c,0xd1, // vhaddps dst aliases lhs
            0xc5,0xfe,0x7f,0x17,0xcc};
        cpu.write(pc, bytes);
        cpu.write(data, std::bit_cast<Bytes>(left));
        cpu.write(data + 32, std::bit_cast<Bytes>(right));
        cpu.write(data + 64, std::bit_cast<std::array<uint8_t, 4>>(mode));
        const auto id = cpu.create({.rip=pc, .rdi=data});
        const auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
        Bytes out{};
        cpu.read(data, out);
        if (result.reason != Reason::service || std::bit_cast<Words>(out) != expected ||
            cpu.jump_state(id).mxcsr != (mode | flags))
            throw std::runtime_error("VHADDPS lanes or MXCSR at case " + std::to_string((pc-code)/32));
        pc += 32;
    };
    constexpr uint32_t neg = 0x80000000u, tiny = 0x00800000u, one = 0x3f800000u, max = 0x7f7fffffu;
    // Inactive upper inputs cannot raise invalid. Tie rounds to even and
    // overflow sets both OE and PE without losing the prior sticky bit.
    run(false, {one, 0x33800000, neg, neg, 0x7f800001}, {max, max, one, neg|one},
        0x1f84, {one, neg, 0x7f800000, 0}, 0x28);
    // Cancellation across the minimum-normal boundary, with and without FTZ.
    for (bool ftz : {false, true}) {
        const auto low = ftz ? 0u : 1u;
        run(true, {one, one, neg, neg, tiny+1, neg|tiny, tiny, (neg|tiny)+1},
            {one, neg|one, one, 0, neg, neg, neg, one}, ftz ? 0x9f80 : 0x1f80,
            {0x40000000, neg, 0, one, low, neg|low, neg, one}, ftz ? 0x30 : 0);
    }
    // Fall back on a late exceptional lane, including the earlier sum's flags.
    run(true, {one, 0x33800000, one, 0, 0x7f800123, one, neg|1, neg}, {},
        0x1fc0, {one, one, 0, 0, 0x7fc00123, neg, 0, 0}, 0x21);
}

void probe(Engine& cpu, uint64_t pc, uint8_t op, bool wide, Source form) {
    Words input{0x7f800123, 0x80000000, 2, 3, 4, 5, 6, 7};
    Words control{0xfffffffe, 7, 1, 0, 0x80000001, 3, 6, 4};
    Words expected{2, 3, input[1], input[0], 5, 7, 6, 4};
    const bool add = op == 0x7c;
    if (op == 0x0d) {
        // VPERMILPD selects by bit 1 of each low dword, ignoring bit 0.
        expected = {2, 3, input[0], input[1], 4, 5, 6, 7};
    } else if (add) {
        input = std::bit_cast<Words>(Floats{1,2,3,4,5,6,7,8});
        control = std::bit_cast<Words>(Floats{10,20,30,40,50,60,70,80});
        expected = std::bit_cast<Words>(Floats{3,7,30,70,11,15,110,150});
    }
    if (!wide) std::fill(expected.begin() + 4, expected.end(), 0);

    const bool reg = form == Source::reg;
    const bool fault = form == Source::crossing;
    const unsigned width = wide ? 32 : 16;
    const auto address = end - width + fault;
    const uint8_t map = add ? 1 : 2;
    const uint8_t vex = (add ? 0x5b : 0x59) | (wide ? 4 : 0) |
                        ((form == Source::reserved_w || (add && reg)) ? 0x80 : 0);
    std::vector<uint8_t> bytes{
        0xc5, 0xfe, 0x6f, 0x27,     // vmovdqu ymm4, [rdi]
        0xc5, 0x7e, 0x6f, 0x47, 32, // vmovdqu ymm8, [rdi+32]
        0xc4, uint8_t((reg ? 0x40 : 0xe0) | map), vex, op, uint8_t(reg ? 0xc0 : 0x25)
    };
    // Alias the result with the control register or the first source.
    if (!reg) {
        const uint32_t disp = address - (pc + bytes.size() + 4);
        for (unsigned i = 0; i < 4; ++i) bytes.push_back(disp >> (8 * i));
    }
    bytes.insert(bytes.end(), {0xc5, uint8_t(reg ? 0x7e : 0xfe), 0x7f, uint8_t(reg ? 7 : 0x27), 0xcc});
    cpu.write(pc, bytes);
    cpu.write(data, std::bit_cast<Bytes>(input));
    const auto indices = std::bit_cast<Bytes>(control);
    cpu.write(data + 32, indices);
    cpu.write(address, {indices.data(), width - fault});
    const auto id = cpu.create({.rip = pc, .rdi = data});
    const auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
    Bytes output{};
    cpu.read(data, output);
    if (fault || form == Source::reserved_w) {
        if (result.reason == Reason::fault && result.state.rip == pc + 9 &&
            result.detail == (fault ? "read_unmapped" : "invalid_instruction") &&
            (!fault || result.fault_address == end)) return;
    } else if (result.reason == Reason::service && result.trap_pc == pc + bytes.size() - 1 &&
               std::bit_cast<Words>(output) == expected) return;
    std::fprintf(stderr, "opcode=%x wide=%d form=%d %s rip=%llx\n",
                 op, wide, int(form), result.detail.c_str(), result.state.rip);
    throw std::runtime_error("variable permute or horizontal add");
}
}

int main(int argc, char** argv) try {
    auto make = [&] { return argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn(); };
    horizontal_status(*make());
    auto cpu = make();
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    auto pc = code;
    for (uint8_t op : {0x46, 0x06}) permute_halves(*cpu, pc, op);
    for (uint8_t op : {0x0c, 0x0d, 0x7c}) {
        for (bool wide : {true, false}) {
            for (auto form : {Source::relative, Source::reg, Source::crossing, Source::reserved_w}) {
                if (op == 0x7c && form == Source::reserved_w) continue;
                probe(*cpu, pc, op, wide, form);
                pc += 64;
            }
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
