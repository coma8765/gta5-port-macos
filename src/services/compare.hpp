#pragma once

#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include "services/libc_binding.hpp"

namespace ps5::services {
// Clang x86_64 -O2 -fomit-frame-pointer for unsigned 32-bit keys:
// mov (%rdi),%eax; cmp (%rsi),%eax; seta %al; sbb $0,%al;
// movsbl %al,%eax; ret. CF supplies the negative case. This comparator
// reads only the first dword of each record and has no side effects.
inline constexpr std::array<uint8_t, 13> ascending_u32_key{
    0x8b, 0x07, 0x3b, 0x06, 0x0f, 0x97, 0xc0, 0x1c, 0, 0x0f, 0xbe, 0xc0, 0xc3};

inline bool verified_u32_key(cpu::GuestMemory& memory, uint64_t target, uint64_t base, uint64_t bytes) {
    std::array<uint8_t, ascending_u32_key.size()> code{};
    if (!target || target > UINT64_MAX - (code.size() - 1) ||
        (target < base ? base - target < code.size() : target - base < bytes) ||
        memory.read(target, code) != cpu::CopyResult::ok || code != ascending_u32_key)
        return false;
    return true;
}

// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libc.txt#L1226
inline constexpr auto strcmp_nid = "Ovb2dSJOAuE";

inline bool strcmp_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, strcmp_nid);
}

// Same aerolib.csv revision as strcmp. The observed worker compares
// fixed-width records, including bytes after embedded zeroes.
inline constexpr auto memcmp_nid = "DfivPArhucg";
inline bool memcmp_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, memcmp_nid);
}
inline uint32_t guest_memcmp(cpu::GuestMemory& memory, uint64_t a, uint64_t b, uint64_t length) {
    if (length != 6) throw std::runtime_error("unsupported_memcmp_length");
    std::array<uint8_t, 6> left{}, right{};
    if (!a || !b || memory.read(a, left) != cpu::CopyResult::ok || memory.read(b, right) != cpu::CopyResult::ok)
        throw std::runtime_error("memcmp_read_denied");
    for (size_t i = 0; i < left.size(); ++i)
        if (left[i] != right[i]) return static_cast<uint32_t>(left[i] - right[i]);
    return 0;
}

inline constexpr auto qsort_nid = "AEJdIVZTEmo";
inline bool qsort_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, qsort_nid);
}

// Only for the live profile's verified, side-effect-free unsigned comparator.
// Read and validate the complete extent before the single checked copy-out.
inline void sort_u32(cpu::GuestMemory& memory, uint64_t base, uint64_t count, bool low_half = false) {
    static_assert(std::endian::native == std::endian::little);
    if (!base || !count || count > 4096) throw std::runtime_error("invalid_sort_extent");
    std::vector<uint32_t> words(count);
    std::span bytes(reinterpret_cast<uint8_t*>(words.data()), words.size() * sizeof(uint32_t));
    if (memory.read(base, bytes) != cpu::CopyResult::ok) throw std::runtime_error("sort_read_denied");
    if (low_half) {
        std::ranges::sort(words, {}, [](uint32_t record) { return static_cast<uint16_t>(record); });
    } else std::ranges::sort(words);
    if (memory.write(base, bytes) != cpu::CopyResult::ok) throw std::runtime_error("sort_write_denied");
}

// C specifies the sign by unsigned byte order. Use the arithmetic difference
// convention and return the low 32 bits of the guest int (SysV AMD64 EAX).
// https://pubs.opengroup.org/onlinepubs/9699919799/functions/strcmp.html
// https://man7.org/linux/man-pages/man3/strcmp.3.html#CAVEATS
// https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L806-822
inline uint32_t guest_strcmp(cpu::GuestMemory& memory, uint64_t a, uint64_t b) {
    if (!a || !b) throw std::runtime_error("strcmp_read_denied");
    for (uint64_t i = 0; i < 4096; ++i) {
        uint8_t left{}, right{};
        if (a > UINT64_MAX - i || b > UINT64_MAX - i ||
            memory.read(a + i, {&left, 1}) != cpu::CopyResult::ok ||
            memory.read(b + i, {&right, 1}) != cpu::CopyResult::ok)
            throw std::runtime_error("strcmp_read_denied");
        if (left != right || !left)
            return static_cast<uint32_t>(left - right);
    }
    throw std::runtime_error("strcmp_limit");
}
}
