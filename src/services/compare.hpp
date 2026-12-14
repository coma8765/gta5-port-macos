#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

namespace ps5::services {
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
