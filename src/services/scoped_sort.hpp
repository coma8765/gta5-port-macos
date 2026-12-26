#pragma once
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <vector>

namespace ps5::services {
// Recognize a leaf SysV comparator by its dataflow. All instructions must
// be present in executable guest text. No indirect host call or guest patch.
inline constexpr size_t scalar_compare_size = 30;
inline bool ascending_float_comparator(std::span<const uint8_t,scalar_compare_size> code) {
    size_t pc = 0;
    auto byte = [&](unsigned expected) { return code[pc++] == expected; };
    auto modrm = [](unsigned dst, unsigned src) { return 0xc0 | (dst << 3) | src; };
    const unsigned diff = (code[3] >> 3) & 7;
    const unsigned zero = (code[11] >> 3) & 7;
    const unsigned flag = code[13] & 7;
    if (diff == zero || !flag || flag >= 3) return false;
    // VEX.128, low registers. VMOVSS [rdi], VSUBSS [rsi], VXORPS.
    auto vex = [&](unsigned opcode, unsigned operand, unsigned pp, unsigned args) {
        return byte(0xc5) && byte(0x80 | ((15-operand)<<3) | pp) && byte(opcode) && byte(args);
    };
    if (!vex(0x10,0,2,(diff<<3)|7) || !vex(0x5c,diff,2,(diff<<3)|6) ||
        !vex(0x57,zero,0,modrm(zero,zero))) return false;
    // Clear the SETA destination and initialize EAX to -1. VUCOMISS
    // compares difference to zero. CMOVAE selects 0 or 1 for >= 0.
    if (!byte(0x31) || !byte(modrm(flag,flag)) || !byte(0xb8)) return false;
    for (int i=0; i<4; ++i) if (!byte(0xff)) return false;
    return vex(0x2e,0,0,modrm(diff,zero)) &&
           byte(0x0f) && byte(0x97) && byte(modrm(0,flag)) &&
           byte(0x0f) && byte(0x43) && byte(modrm(0,flag)) && byte(0xc3);
}

inline void sort_difference(std::vector<uint32_t>& values) {
    // SUB returns the signed low 32 bits of the difference. Project around
    // one input so wrap through zero is allowed. Only a span strictly below
    // half the modulus guarantees the same sign for every pair.
    auto key = [origin=values.front()](uint32_t value) {
        return std::bit_cast<int32_t>(value - origin);
    };
    const auto [low, high] = std::ranges::minmax_element(values, {}, key);
    if (int64_t(key(*high)) - key(*low) > INT32_MAX)
        throw std::runtime_error("ambiguous_sort_difference");
    std::ranges::sort(values, {}, key);
}

inline void sort_finite_float(std::vector<uint32_t>& values) {
    // Unordered comparisons cannot provide a strict weak ordering. Keep
    // signed zeroes equivalent and preserve their original representations.
    for (auto v : values) {
        const auto magnitude = v & 0x7fffffffu;
        if (magnitude >= 0x7f800000u || (magnitude && magnitude < 0x00800000u))
            throw std::runtime_error("unsupported_sort_float");
    }
    // Normal operands can still subtract to a subnormal. Reject those
    // pairs regardless of guest DAZ/FTZ mode. A closest pair is adjacent
    // in sorted order, and double can represent its tiny difference.
    auto number = [](uint32_t bits) { return double(std::bit_cast<float>(bits)); };
    std::stable_sort(values.begin(),values.end(),[&](uint32_t a, uint32_t b) {
        return number(a) < number(b);
    });
    for (size_t i=1; i<values.size(); ++i) {
        const auto difference = number(values[i]) - number(values[i-1]);
        if (difference && difference < 0x1p-126)
            throw std::runtime_error("unsupported_sort_float");
    }
}

inline uint64_t scoped_sort(cpu::GuestMemory& memory, const cpu::Registers& args, auto&& executable) {
    // qsort is void. Empty and singleton arrays need no memory access.
    if (args.rsi < 2) return args.rax;
    if (!args.rdi || args.rsi > 4096 || args.rdx != 4 || args.rdi > UINT64_MAX-4*args.rsi)
        throw std::runtime_error("invalid_sort_extent");
    std::array<uint8_t,scalar_compare_size> code{};
    // MOV EAX,[RDI]; SUB EAX,[RSI]; RET. Read only the short leaf when
    // it ends at the text boundary. Longer leaves require full validation.
    constexpr std::array<uint8_t,5> subtract{0x8b,0x07,0x2b,0x06,0xc3};
    auto prefix = std::span(code).first(subtract.size());
    if (!args.rcx || !executable(args.rcx,prefix))
        throw std::runtime_error("unsupported_sort_comparator");
    const bool difference = std::ranges::equal(prefix,subtract);
    if (!difference && (!executable(args.rcx,std::span(code)) || !ascending_float_comparator(code)))
        throw std::runtime_error("unsupported_sort_comparator");
    static_assert(std::endian::native == std::endian::little);
    std::vector<uint32_t> values(args.rsi);
    std::span bytes(reinterpret_cast<uint8_t*>(values.data()),values.size()*4);
    if (memory.read(args.rdi,bytes) != cpu::CopyResult::ok) throw std::runtime_error("sort_read_denied");
    if (difference) sort_difference(values);
    else sort_finite_float(values);
    if (memory.write(args.rdi,bytes) != cpu::CopyResult::ok) throw std::runtime_error("sort_write_denied");
    return args.rax;
}
}
