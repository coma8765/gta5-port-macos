#pragma once
#include "ps5/cpu.hpp"

#include <bit>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <string_view>
#include <type_traits>

namespace ps5::services {
// claimore22/ps5rs 6122a08e, data/stubs/by_library/libc.txt.
inline constexpr std::string_view wcstol_nid = "d3dMyWORw8A";
inline constexpr std::string_view wcstoll_nid = "34nH7v2xvNQ";
inline constexpr std::string_view wcstoull_nid = "DAbZ-Vfu6lQ";
inline constexpr std::array scoped_numbers_nids{wcstol_nid, wcstoll_nid, wcstoull_nid};
inline constexpr std::string_view wcstod_nid = "7-a7sBHeUQ8", wcstof_nid = "7SXNu+0KBYQ";

namespace scoped_number_detail {
using Prefix = std::array<char, 4096>;
inline size_t read_prefix(cpu::GuestMemory& memory, const cpu::Registers& r, Prefix& prefix) {
    // AsciiPrefix stops at the first NUL or non-ASCII UTF-16 code unit.
    size_t size = 0;
    for (; size < prefix.size(); ++size) {
        std::array<uint8_t, 2> unit;
        if (!r.rdi || r.rdi > UINT64_MAX - 2 * size - 1 ||
            memory.read(r.rdi + 2 * size, unit) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_numbers_read_denied");
        if (unit[1] || !unit[0] || unit[0] >= 128) break;
        prefix[size] = static_cast<char>(unit[0]);
    }
    if (size == prefix.size()) throw std::runtime_error("scoped_numbers_limit");
    prefix[size] = 0;
    return size;
}

inline void store_end(cpu::GuestMemory& memory, const cpu::Registers& r, size_t consumed) {
    if (!r.rsi) return;
    const uint64_t end = r.rdi + 2 * consumed;
    std::array<uint8_t, 8> bytes;
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<uint8_t>(end >> (8 * i));
    if (r.rsi > UINT64_MAX - 7 || memory.write(r.rsi, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("scoped_numbers_write_denied");
}

// AnyPS5 Strings.cpp NanValue: digits are hexadecimal even without 0x.
// A space separates 32-bit words. Ignore digits beyond the available words.
template<class T>
inline T nan_value(bool negative, std::string_view tail, size_t& consumed) {
    using Bits = std::conditional_t<std::is_same_v<T, float>, uint32_t, uint64_t>;
    constexpr Bits quiet = sizeof(Bits) == 4 ? Bits(0x7fc00000) : Bits(0x7ff8000000000000ull);
    constexpr Bits mask = sizeof(Bits) == 4 ? Bits(0xffffff) : Bits(0xfffffffffffffull);
    Bits payload{};
    if (tail.starts_with('(')) {
        const auto close = tail.find(')');
        if (close != tail.npos) consumed += close + 1;
        auto body = tail.substr(1, close - 1);
        size_t used = 0;
        bool valid = true;
        while (!body.empty()) {
            if (body.front() <= ' ') {
                body.remove_prefix(1);
                continue;
            }
            if (body.starts_with("0x") || body.starts_with("0X")) body.remove_prefix(2);
            Bits group{};
            size_t digits = 0;
            while (!body.empty() && body.front() > ' ') {
                const char ch = body.front();
                body.remove_prefix(1);
                const int lower = ch | 32;
                const int digit = ch >= '0' && ch <= '9' ? ch - '0' :
                                  lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : -1;
                if (digit < 0) valid = false;
                else if (used + digits < sizeof(Bits) * 2) {
                    group = (group << 4) | Bits(digit);
                    ++digits;
                }
            }
            if (digits) {
                if (!used) payload = group;
                else if constexpr (sizeof(Bits) == 8) payload = (payload << 32) | group;
                used += digits <= 8 ? 8 : 16;
            }
        }
        payload &= mask;
        if (!valid || !used) payload = 0;
        else if (!payload) payload = 1;
    }
    const Bits sign = negative ? Bits(1) << (8 * sizeof(Bits) - 1) : 0;
    return std::bit_cast<T>(sign | quiet | payload);
}

// ParseAsciiPrefix / ParseFloatHost. The scoped runtime uses the C locale.
// Parse directly at the requested precision, preserving the host's errno.
template<class T>
inline T floating(cpu::GuestMemory& memory, const cpu::Registers& r) {
    Prefix prefix;
    const auto size = read_prefix(memory, r, prefix);
    std::string_view subject(prefix.data(), size);
    const auto first = subject.find_first_not_of(" \t\n\v\f\r");
    subject.remove_prefix(first == subject.npos ? size : first);
    const bool negative = subject.starts_with('-');
    if (negative || subject.starts_with('+')) subject.remove_prefix(1);
    size_t consumed{};
    T value{};
    if (subject.size() >= 3 && (subject[0] | 32) == 'n' &&
        (subject[1] | 32) == 'a' && (subject[2] | 32) == 'n') {
        consumed = size - subject.size() + 3;
        value = nan_value<T>(negative, subject.substr(3), consumed);
    } else {
        char* end{};
        const int saved = errno;
        if constexpr (std::is_same_v<T, float>) value = std::strtof(prefix.data(), &end);
        else value = std::strtod(prefix.data(), &end);
        errno = saved;
        consumed = static_cast<size_t>(end - prefix.data());
        if (!consumed) value = std::is_same_v<T, float> && negative && !subject.empty() ? -T{0} : T{0};
    }
    store_end(memory, r, consumed);
    return value;
}
}

inline double scoped_wcstod(cpu::GuestMemory& memory, const cpu::Registers& r) {
    return scoped_number_detail::floating<double>(memory, r);
}
inline float scoped_wcstof(cpu::GuestMemory& memory, const cpu::Registers& r) {
    return scoped_number_detail::floating<float>(memory, r);
}

// AnyPS5 7251c7a8 libc/src/Strings.cpp, WcstoullHost and wcstoll.
// Both signed exports use guest int64. Saturation is observable through
// the result, but the service has no guest errno storage for ERANGE.
inline uint64_t scoped_numbers(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    const bool is_signed = nid != wcstoull_nid;
    if (is_signed && nid != wcstol_nid && nid != wcstoll_nid)
        throw std::runtime_error("unsupported_scoped_numbers");
    scoped_number_detail::Prefix prefix;
    const auto size = scoped_number_detail::read_prefix(memory, r, prefix);
    auto finish = [&](uint64_t value, size_t consumed) {
        scoped_number_detail::store_end(memory, r, consumed);
        return value;
    };
    // RejectIntegerBase with setError=false returns no conversion.
    int base = static_cast<int32_t>(r.rdx);
    if (base < 0 || base == 1 || base > 36) return finish(0, 0);
    std::string_view text(prefix.data(), size);
    auto take_sign = [&] {
        while (!text.empty() && (text.front() == ' ' || (text.front() >= '\t' && text.front() <= '\r')))
            text.remove_prefix(1);
        const bool negative = text.starts_with('-');
        if (negative || text.starts_with('+')) text.remove_prefix(1);
        return negative;
    };
    // The signed wrapper strips one sign before invoking the unsigned parser.
    const bool negative = is_signed && take_sign();
    const bool negate_magnitude = take_sign();
    if ((base == 0 || base == 16) && (text.starts_with("0x") || text.starts_with("0X"))) {
        text.remove_prefix(2);
        base = 16;
    } else if (!base) {
        base = text.starts_with('0') ? 8 : 10;
    }
    // from_chars consumes neither a sign nor a binary prefix for uint64_t.
    uint64_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (parsed.ec == std::errc::invalid_argument) return finish(0, 0);
    const size_t consumed = static_cast<size_t>(parsed.ptr - prefix.data());
    if (parsed.ec == std::errc::result_out_of_range) value = UINT64_MAX;
    else if (negate_magnitude) value = 0 - value;
    if (is_signed) {
        const uint64_t limit = negative ? uint64_t{1} << 63 : INT64_MAX;
        if (value > limit) value = limit;
        if (negative) value = 0 - value;
    }
    return finish(value, consumed);
}
}
