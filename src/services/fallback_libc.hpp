#pragma once

#include "fallback_format.hpp"
#include "libc_binding.hpp"
#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::services {
// claimore22/ps5rs 6122a08e data/stubs/by_library/libc.txt.
// AnyPS5 7251c7a8 core/libs/prx/libc/src/Strings.cpp:30-32,70-95,
// 692-698,748-782,1121-1205 and StringExtensions.cpp:230-235.
inline constexpr auto wcscpy_nid = "FM5NPnLqBc8";
inline bool wcscpy_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, wcscpy_nid);
}

inline constexpr std::array<std::string_view, 24> fallback_libc_nids{
    "DfivPArhucg", "8u8lPzUEq+U", // memcmp, memchr
    "Ovb2dSJOAuE", "aesyjrHVWy4", // strcmp, strncmp
    "ob5xAW4ln-0", "9yDWMxEFdJU", // strchr, strrchr
    "5jNubw4vlAA", "6sJWiWSRuqk", // strnlen, strncpy
    "pNtJdE3x49E", "E8wCoUEbfzk", // wcscmp, wcsncmp
    "u0XOsuOmOzc", // vswprintf
    wcscpy_nid, "0nV21JjYCH8", "KZm8HUIX2Rw", // wcscpy, wcsncpy, wcscat
    "Ezzq78ZgHPs", "g3ShSirD50I", "WDpobjImAb4", // wcschr, wcsrchr, wcsstr
    "YQ0navp+YIc", // puts
    "kiZSXIWd9vg", "Ls4tzzhimqQ", // strcpy, strcat
    "viiwFMaNamA", "AV6ipCNa4Rw", "pXvbDfchu6k", "kHg45qPC6f0" // strstr, strcasecmp, strncasecmp, strncat
};

// Scoped primary memcmp and any missing-import adapter use the same binary
// comparison. The original launcher's six-byte record service stays strict.
inline uint32_t scoped_memcmp(cpu::GuestMemory& memory, uint64_t a, uint64_t b, uint64_t size) {
    if (size > (1u << 20)) throw std::runtime_error("fallback_libc_limit");
    if (size && (!a || !b || size - 1 > UINT64_MAX - a || size - 1 > UINT64_MAX - b))
        throw std::runtime_error("fallback_libc_read_denied");
    // Read only complete blocks inside the requested span. If either read
    // crosses an inaccessible boundary, retry bytewise so a decisive prefix
    // still wins. Preserve the exact unsigned-byte difference in EAX.
    uint64_t i = 0;
    std::array<uint8_t, 64> lhs, rhs;
    while (size - i >= lhs.size()) {
        if (memory.read(a + i, lhs) != cpu::CopyResult::ok ||
            memory.read(b + i, rhs) != cpu::CopyResult::ok) break;
        if (lhs != rhs) {
            const auto mismatch = std::mismatch(lhs.begin(), lhs.end(), rhs.begin());
            return uint32_t(*mismatch.first - *mismatch.second);
        }
        i += lhs.size();
    }
    for (; i < size; ++i) {
        uint8_t left{}, right{};
        if (memory.read(a + i, {&left, 1}) != cpu::CopyResult::ok ||
            memory.read(b + i, {&right, 1}) != cpu::CopyResult::ok)
            throw std::runtime_error("fallback_libc_read_denied");
        if (left != right) return uint32_t(left - right);
    }
    return 0;
}

// The caller qualifies the bare libc NID. Comparisons return guest EAX;
// search results are guest addresses. Read strings only through the first
// decisive unit, including a terminator at the end of a readable mapping.
inline uint64_t fallback_libc(std::string_view nid, cpu::GuestMemory& memory,
                              const cpu::Registers& r) {
    constexpr uint64_t string_limit = 4096, binary_limit = 1u << 20;
    const auto& [compare_bytes, find_byte, compare, compare_n, find_first, find_last,
                 length_n, copy_n, compare_wide, compare_wide_n, format,
                 wide_copy, wide_copy_n, wide_cat, wide_first, wide_last, wide_sub, put_line,
                 copy, cat, sub, icmp, icmp_n, cat_n] = fallback_libc_nids;
    if (nid == format) return scoped_vswprintf(memory, r);
    auto unit = [&](uint64_t base, uint64_t i, uint64_t width = 1) -> int {
        std::array<uint8_t, 2> bytes{};
        if (!base || base > UINT64_MAX - i * width - (width - 1) ||
            memory.read(base + i * width, std::span(bytes).first(width)) != cpu::CopyResult::ok)
            throw std::runtime_error("fallback_libc_read_denied");
        return bytes[0] | (int(bytes[1]) << 8);
    };

    // Match Formatting.cpp:1264 success after consuming the full string.
    // Scoped stdout discards text like scoped_printf, including the newline.
    if (nid == put_line) {
        for (uint64_t i = 0; i < string_limit; ++i)
            if (!unit(r.rdi, i)) return 0;
        throw std::runtime_error("fallback_libc_limit");
    }
    if (nid == copy || nid == cat || nid == cat_n || nid == wide_copy || nid == wide_copy_n || nid == wide_cat) {
        const uint64_t width = nid == copy || nid == cat || nid == cat_n ? 1 : 2;
        const bool bounded = nid == wide_copy_n;
        if ((bounded || nid == cat_n) && !r.rdx) return r.rdi;
        // wcsncpy takes an explicit output capacity in UTF-16 units. Bound
        // the entire padded write before converting to bytes or allocating.
        if (bounded && r.rdx > binary_limit / 2) throw std::runtime_error("fallback_libc_limit");
        uint64_t prefix = 0;
        if (nid == cat || nid == wide_cat || nid == cat_n) {
            while (prefix < string_limit && unit(r.rdi, prefix, width)) ++prefix;
            if (prefix == string_limit) throw std::runtime_error("fallback_libc_limit");
        }
        const auto dest = r.rdi + prefix * width;
        const auto limit = bounded ? r.rdx : string_limit - prefix;
        std::vector<uint8_t> data(width * limit);
        uint64_t read = 0;
        bool append_nul = false;
        for (; read < limit;) {
            // strncat appends a NUL even when the source ends at the count.
            if (nid == cat_n && read == r.rdx) { append_nul = true; break; }
            const int value = unit(r.rsi, read, width);
            data[width * read] = uint8_t(value);
            if (width == 2) data[width * read + 1] = uint8_t(value >> 8);
            ++read;
            if (!value) break;
            if (!bounded && read == limit) throw std::runtime_error("fallback_libc_limit");
        }
        const auto size = width * (bounded ? limit : read + append_nul);
        if (!dest || dest > UINT64_MAX - (size - 1))
            throw std::runtime_error("fallback_libc_write_denied");
        if (r.rdi >= r.rsi ? r.rdi - r.rsi < width * read : r.rsi - r.rdi < width * prefix + size)
            throw std::runtime_error("fallback_libc_overlap");
        if (memory.write(dest, std::span(data).first(size)) != cpu::CopyResult::ok)
            throw std::runtime_error("fallback_libc_write_denied");
        return r.rdi;
    }
    if (nid == wide_first || nid == wide_last || nid == wide_sub || nid == sub) {
        const uint64_t width = nid == sub ? 1 : 2;
        uint64_t found = 0;
        std::u16string needle, haystack;
        if (nid == wide_sub || nid == sub) {
            for (uint64_t i = 0; i < string_limit; ++i) {
                const auto value = unit(r.rsi, i, width);
                if (!value) break;
                needle.push_back(char16_t(value));
            }
            if (needle.empty()) return r.rdi;
            if (needle.size() == string_limit) throw std::runtime_error("fallback_libc_limit");
        }
        for (uint64_t i = 0; i < string_limit; ++i) {
            const auto value = unit(r.rdi, i, width);
            if (nid == wide_sub || nid == sub) {
                if (!value) return 0;
                haystack.push_back(char16_t(value));
                if (haystack.ends_with(needle)) return r.rdi + width * (i + 1 - needle.size());
            } else if (value == uint16_t(r.rsi)) {
                found = r.rdi + 2 * i;
                if (nid == wide_first) return found;
            }
            if (!value) return found;
        }
        throw std::runtime_error("fallback_libc_limit");
    }

    if (nid == compare_bytes) return scoped_memcmp(memory, r.rdi, r.rsi, r.rdx);
    if (nid == find_byte) {
        if (r.rdx > binary_limit) throw std::runtime_error("fallback_libc_limit");
        if (r.rdx && r.rdx - 1 > UINT64_MAX - r.rdi)
            throw std::runtime_error("fallback_libc_read_denied");
        for (uint64_t i = 0; i < r.rdx; ++i)
            if (unit(r.rdi, i) == uint8_t(r.rsi)) return r.rdi + i;
        return 0;
    }

    const bool insensitive = nid == icmp || nid == icmp_n;
    if (insensitive || nid == compare || nid == compare_n || nid == compare_wide || nid == compare_wide_n) {
        const bool wide = nid == compare_wide || nid == compare_wide_n;
        const auto count = nid == compare_n || nid == compare_wide_n || nid == icmp_n ? r.rdx : UINT64_MAX;
        auto fold = [&](int c) { return insensitive && c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
        for (uint64_t i = 0; i < std::min(count, string_limit); ++i) {
            const auto left = fold(unit(r.rdi, i, wide ? 2 : 1));
            const auto right = fold(unit(r.rsi, i, wide ? 2 : 1));
            if (left != right)
                return uint32_t(wide || insensitive ? (left < right ? -1 : 1) : left - right);
            if (!left) return 0;
        }
        if (count <= string_limit) return 0;
        throw std::runtime_error("fallback_libc_limit");
    }

    if (nid == find_first || nid == find_last || nid == length_n) {
        const bool length = nid == length_n;
        const auto count = length ? r.rsi : UINT64_MAX;
        uint64_t found = 0;
        for (uint64_t i = 0; i < std::min(count, string_limit); ++i) {
            const auto byte = unit(r.rdi, i);
            if (!length && byte == uint8_t(r.rsi)) {
                found = r.rdi + i;
                if (nid == find_first) return found;
            }
            if (!byte) return length ? i : found;
        }
        if (count <= string_limit) return count;
        throw std::runtime_error("fallback_libc_limit");
    }

    if (nid == copy_n) {
        if (!r.rdx) return r.rdi;
        if (r.rdx > string_limit) throw std::runtime_error("fallback_libc_limit");
        if (!r.rdi || r.rdi > UINT64_MAX - (r.rdx - 1))
            throw std::runtime_error("fallback_libc_write_denied");
        // Stage the prefix and zero padding for one checked copy-out. A
        // truncated source does not acquire an extra terminating byte.
        std::array<uint8_t, string_limit> bytes;
        uint64_t read = 0;
        while (read < r.rdx) {
            bytes[read] = uint8_t(unit(r.rsi, read));
            if (!bytes[read++]) break;
        }
        std::fill(bytes.begin()+read, bytes.begin()+r.rdx, 0);
        if (r.rdi >= r.rsi ? r.rdi - r.rsi < read : r.rsi - r.rdi < r.rdx)
            throw std::runtime_error("fallback_libc_overlap");
        if (memory.write(r.rdi, std::span(bytes).first(r.rdx)) != cpu::CopyResult::ok)
            throw std::runtime_error("fallback_libc_write_denied");
        return r.rdi;
    }
    throw std::runtime_error("unsupported_fallback_libc");
}
}
