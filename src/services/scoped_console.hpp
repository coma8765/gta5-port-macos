#pragma once

#include "ps5/cpu.hpp"
#include <string_view>

namespace ps5::services {
// claimore22/ps5rs 6122a08e, data/stubs/by_library/libc.txt.
inline constexpr std::string_view scoped_wprintf_nid = "OGVdXU3E-xg";
inline constexpr std::string_view scoped_fflush_nid = "MUjC4lbHrK4";
inline constexpr std::string_view scoped_stdout_nid = "2sWzhYqFH4E";
inline constexpr std::array scoped_console_nids{scoped_wprintf_nid, scoped_fflush_nid};

// AnyPS5 7251c7a8 libc/src/FormattingWide.cpp (FormatWideInto, wprintf)
// and fallback_format.hpp. Count UTF-16 units without producing output.
// Direct SysV calls only: at most five GP arguments, no stack or FP args.
// Literals, %%, %ls/%lc (UTF-16), %s/%c (ASCII), %p, and d/i/u/x/X
// with optional l/ll/z. No flags, widths, precision or positional arguments.
// Each string including NUL and the total expansion are bounded to 4096 units.
inline uint64_t scoped_wprintf(cpu::GuestMemory& memory, const cpu::Registers& r) {
    if (r.rax & 0xff) throw std::runtime_error("unsupported_wprintf_arguments");
    const std::array args{r.rsi, r.rdx, r.rcx, r.r8, r.r9};
    constexpr size_t limit = 4096;
    size_t pos = 0, arg = 0, count = 0;
    auto unit = [&](uint64_t base, size_t index, bool wide) -> char16_t {
        if (index >= limit) throw std::runtime_error("scoped_wprintf_limit");
        const size_t width = wide ? 2 : 1, offset = index * width;
        std::array<uint8_t, 2> bytes{};
        if (!base || base > UINT64_MAX - offset - (width - 1) ||
            memory.read(base + offset, std::span(bytes).first(width)) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_wprintf_read_denied");
        if (!wide && bytes[0] >= 128) throw std::runtime_error("unsupported_wprintf_encoding");
        return char16_t(bytes[0] | (bytes[1] << 8));
    };
    auto take = [&] { return unit(r.rdi, pos++, true); };
    auto add = [&](size_t n) {
        if (n > limit - count) throw std::runtime_error("scoped_wprintf_limit");
        count += n;
    };
    auto character = [&](char16_t c, auto next) {
        if (c >= 0xd800 && c <= 0xdfff) {
            if (c >= 0xdc00) throw std::runtime_error("unsupported_wprintf_encoding");
            auto low = next();
            if (low < 0xdc00 || low > 0xdfff) throw std::runtime_error("unsupported_wprintf_encoding");
            add(2);
        } else add(1);
    };
    while (auto c = take()) {
        if (c != '%' || (c = take()) == '%') {
            character(c, take);
            continue;
        }
        const auto modifier = c == 'l' || c == 'z' ? c : 0;
        if (modifier) c = take();
        const bool twice = modifier == 'l' && c == 'l';
        if (twice) c = take();
        if (arg == args.size()) throw std::runtime_error("unsupported_wprintf_arguments");
        const auto value = args[arg++];
        if ((c == 's' || c == 'c') && !twice && modifier != 'z') {
            const bool wide = modifier == 'l';
            if (c == 's') {
                if (!value) add(6); // (null)
                else {
                    size_t index = 0;
                    auto next = [&] { return unit(value, index++, wide); };
                    while (auto ch = next()) character(ch, next);
                }
            } else {
                const auto ch = wide ? uint16_t(value) : uint8_t(value);
                if ((!wide && ch >= 128) || (ch >= 0xd800 && ch <= 0xdfff))
                    throw std::runtime_error("unsupported_wprintf_encoding");
                add(1);
            }
        } else if (c == 'd' || c == 'i' || c == 'u' || c == 'x' || c == 'X' || (c == 'p' && !modifier)) {
            const bool full = modifier || c == 'p';
            uint64_t magnitude = full ? value : uint32_t(value);
            if ((c == 'd' || c == 'i') && (magnitude >> (full ? 63 : 31))) {
                add(1);
                magnitude = full ? 0 - magnitude : uint32_t(0 - magnitude);
            }
            const unsigned base = c == 'x' || c == 'X' || c == 'p' ? 16 : 10;
            do {
                add(1);
                magnitude /= base;
            } while (magnitude);
        } else throw std::runtime_error("unsupported_wprintf_format");
    }
    return count;
}

// AnyPS5 libc/src/FileAndHeap.cpp::fflush. The scoped sink has no pending
// bytes. Only the actual session _Stdout object qualifies, never NULL (all
// streams), an interior address, a descriptor, or an arbitrary FILE*.
inline uint64_t scoped_console(std::string_view nid, cpu::GuestMemory& memory,
                               const cpu::Registers& r, uint64_t stdout_address) {
    if (nid == scoped_wprintf_nid) return scoped_wprintf(memory, r);
    if (nid != scoped_fflush_nid) throw std::runtime_error("unsupported_scoped_console");
    if (!stdout_address || r.rdi != stdout_address) throw std::runtime_error("unsupported_fflush_stream");
    return 0;
}
}
