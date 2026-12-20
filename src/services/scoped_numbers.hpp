#pragma once
#include "ps5/cpu.hpp"

#include <charconv>
#include <string_view>

namespace ps5::services {
// claimore22/ps5rs 6122a08e, data/stubs/by_library/libc.txt.
inline constexpr std::string_view wcstol_nid = "d3dMyWORw8A";
inline constexpr std::string_view wcstoll_nid = "34nH7v2xvNQ";
inline constexpr std::string_view wcstoull_nid = "DAbZ-Vfu6lQ";
inline constexpr std::array scoped_numbers_nids{wcstol_nid, wcstoll_nid, wcstoull_nid};

// AnyPS5 7251c7a8 libc/src/Strings.cpp, WcstoullHost and wcstoll.
// Both signed exports use guest int64. Saturation is observable through
// the result, but the service has no guest errno storage for ERANGE.
inline uint64_t scoped_numbers(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    const bool is_signed = nid != wcstoull_nid;
    if (is_signed && nid != wcstol_nid && nid != wcstoll_nid)
        throw std::runtime_error("unsupported_scoped_numbers");

    // AsciiPrefix stops at the first NUL or non-ASCII UTF-16 code unit.
    std::array<char, 4096> prefix;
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

    auto finish = [&](uint64_t value, size_t consumed) {
        if (r.rsi) {
            const uint64_t end = r.rdi + 2 * consumed;
            std::array<uint8_t, 8> bytes;
            for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<uint8_t>(end >> (8 * i));
            if (r.rsi > UINT64_MAX - 7 || memory.write(r.rsi, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("scoped_numbers_write_denied");
        }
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
