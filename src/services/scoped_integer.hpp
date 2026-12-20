#pragma once
#include "ps5/cpu.hpp"

#include <bit>
#include <string_view>

namespace ps5::services {
// ps5rs libc.txt: _Stoul, _Stoll, _Stoull, strtoull, strtoll, strtol, strtoul.
inline constexpr std::array<std::string_view, 7> scoped_integer_nids{
    "zlfEH8FmyUA", "7pNKcscKrf8", "q+9E0X3aWpU", "5OqszGpy7Mg",
    "VOBg+iNwB-4", "mXlxhmLNMPg", "QxmSHBCuKTk"
};

// AnyPS5 7251c7a8 libc/{include/SonyCrt.hpp,src/{RuntimeSupport,Strings,
// DinkumwareInternals}.cpp}. Both guest long and long long are 64 bits.
inline uint64_t scoped_integer(std::string_view nid, cpu::GuestMemory& memory,
                               const cpu::Registers& r, uint64_t errno_address) {
    static_assert(std::endian::native == std::endian::little);
    const auto& [stoul, stoll, stoull, u64, i64, slong, ulong_id] = scoped_integer_nids;
    const bool internal = nid == stoul || nid == stoll || nid == stoull;
    const bool is_signed = nid == stoll || nid == i64 || nid == slong;
    if (!internal && !is_signed && nid != u64 && nid != ulong_id)
        throw std::runtime_error("unsupported_scoped_integer");

    auto finish = [&](uint64_t value, size_t consumed, uint32_t error) {
        if (r.rsi > UINT64_MAX - 7) throw std::runtime_error("scoped_integer_write_denied");
        using ErrorBytes = std::array<uint8_t, 4>;
        ErrorBytes prior{};
        if (error) {
            if (!errno_address || errno_address > UINT64_MAX - 3)
                throw std::runtime_error("scoped_errno_write_denied");
            if (r.rsi && r.rsi <= errno_address + 3 && errno_address <= r.rsi + 7)
                throw std::runtime_error("scoped_integer_overlap");
            if ((r.rsi && memory.read(errno_address, prior) != cpu::CopyResult::ok) ||
                memory.write(errno_address, std::bit_cast<ErrorBytes>(error)) != cpu::CopyResult::ok)
                throw std::runtime_error("scoped_errno_write_denied");
        }
        const auto end = std::bit_cast<std::array<uint8_t, 8>>(r.rdi + uint64_t(consumed));
        if (r.rsi && memory.write(r.rsi, end) != cpu::CopyResult::ok) {
            if (error && memory.write(errno_address, prior) != cpu::CopyResult::ok)
                throw std::runtime_error("scoped_integer_rollback_failed");
            throw std::runtime_error("scoped_integer_write_denied");
        }
        return value;
    };

    uint32_t base = uint32_t(r.rdx);
    if (base == 1 || base > 36) return finish(0, 0, internal ? 0 : 22);
    auto byte = [&](size_t offset) {
        if (offset >= 4096) throw std::runtime_error("scoped_integer_limit");
        uint8_t c{};
        if (!r.rdi || r.rdi > UINT64_MAX - offset ||
            memory.read(r.rdi + offset, {&c, 1}) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_integer_read_denied");
        return c;
    };
    size_t pos = 0;
    auto c = byte(pos);
    while (c == ' ' || (c >= '\t' && c <= '\r')) c = byte(++pos);
    const bool negative = c == '-';
    if (negative || c == '+') c = byte(++pos);
    if (c == '0' && (base == 0 || base == 16)) {
        const auto next = byte(pos + 1);
        if (next == 'x' || next == 'X') {
            base = 16;
            pos += 2;
            c = byte(pos);
        }
    }
    if (!base) base = c == '0' ? 8 : 10;
    // No binary prefix. A bare hex prefix has no digits and resets endptr.
    const auto start = pos;
    const uint64_t limit = is_signed ? uint64_t(INT64_MAX) + negative : UINT64_MAX;
    uint64_t value = 0;
    bool overflow = false;
    for (;; c = byte(++pos)) {
        const int lower = c | 32;
        const uint32_t digit = c >= '0' && c <= '9' ? c - '0' :
                               lower >= 'a' && lower <= 'z' ? lower - 'a' + 10 : 36;
        if (digit >= base) break;
        if (value > (limit - digit) / base) overflow = true;
        if (!overflow) value = value * base + digit;
    }
    if (pos == start) return finish(0, 0, 0);
    if (overflow) value = limit;
    if (negative && (is_signed || !overflow)) value = 0 - value;
    return finish(value, pos, overflow ? 34 : 0);
}
}
