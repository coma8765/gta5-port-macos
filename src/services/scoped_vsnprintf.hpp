#pragma once

#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ps5::services {
inline constexpr std::string_view scoped_vsnprintf_nid = "Q2V+iqvjgC0";

// AnyPS5 7251c7a8 libc/src/Formatting.cpp::FormatBounded and
// include/WindowsFormatting.hpp::FormatPointer. As in fallback_format.hpp,
// consume a private SysV cursor. Guest addresses and format strings never
// enter a host printf call. Stage the complete bounded result before copying.
enum class FormatSource { va_list, secure_va_list, direct, discard, bounded_direct, secure_direct, secure_bounded_direct };
struct GuestFormatConstraint {};
inline uint64_t scoped_format(cpu::GuestMemory& memory, const cpu::Registers& r,
                              FormatSource source) {
    constexpr size_t limit = 4096;
    static_assert(std::endian::native == std::endian::little);
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("fallback_format_limit");
    };
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_vsnprintf_format");
    };
    // Track the first source byte at or beyond dst for the overlap check.
    uint64_t overlap = UINT64_MAX;
    auto read = [&]<class T>(uint64_t base, size_t offset, T& value) {
        if (!base || base > UINT64_MAX - offset - (sizeof(T) - 1) ||
            memory.read(base + offset, {reinterpret_cast<uint8_t*>(&value), sizeof(T)}) != cpu::CopyResult::ok)
            throw std::runtime_error("fallback_format_read_denied");
        const auto at = base + offset;
        if (at >= r.rdi) overlap = std::min(overlap, at - r.rdi);
        else if (r.rdi - at < sizeof(T)) overlap = 0;
    };
    struct Cursor { uint32_t gp, fp; uint64_t overflow, save; } args{};
    static_assert(sizeof(Cursor) == 24);
    bool ready = false;
    size_t spilled = 0;
    const bool bounded = source == FormatSource::bounded_direct || source == FormatSource::secure_direct ||
                         source == FormatSource::secure_bounded_direct;
    const bool secure = source == FormatSource::secure_va_list || source == FormatSource::secure_direct ||
                        source == FormatSource::secure_bounded_direct;
    // snprintf and sprintf_s consume RDX as the third fixed parameter.
    size_t direct_index = bounded ? 1 : 0;
    auto next = [&](bool fp = false) {
        if (bounded || source == FormatSource::direct || source == FormatSource::discard) {
            // sprintf takes two fixed arguments. XMM lanes aren't in Registers.
            require(!fp);
            const std::array gp{r.rdx, r.rcx, r.r8, r.r9};
            if (direct_index < gp.size()) return gp[direct_index++];
            uint64_t word{};
            read(r.rsp, 8 + spilled, word);
            spilled += 8;
            return word;
        }
        if (!ready) {
            read(r.rcx, 0, args);
            if (args.gp > 48 || args.gp % 8) throw std::runtime_error("invalid_format_cursor");
            ready = true;
        }
        if (fp && (args.fp < 48 || args.fp > 176 || args.fp % 16))
            throw std::runtime_error("invalid_format_fp_cursor");
        uint64_t value{};
        auto& offset = fp ? args.fp : args.gp;
        if (offset < (fp ? 176u : 48u)) {
            read(args.save, offset, value);
            offset += fp ? 16 : 8;
        } else {
            read(args.overflow, spilled, value);
            spilled += 8;
        }
        return value;
    };
    size_t pos = 0;
    auto take = [&] {
        check(pos < limit);
        char c{};
        read((source == FormatSource::direct || source == FormatSource::discard) ? r.rsi : r.rdx, pos++, c);
        return c;
    };
    std::string out;
    while (char c = take()) {
        if (c != '%' || (c = take()) == '%') {
            check(out.size() < limit);
            out.push_back(c);
            continue;
        }
        bool left = false, zero = false, alternate = false;
        char sign = 0;
        while (c == '-' || c == '0' || c == '+' || c == ' ' || c == '#') {
            left |= c == '-';
            zero |= c == '0';
            alternate |= c == '#';
            if (c == '+' || (c == ' ' && !sign)) sign = c;
            c = take();
        }
        auto number = [&]() {
            if (c == '*') {
                const int n = std::bit_cast<int32_t>(uint32_t(next()));
                check(n >= -int(limit) && n <= int(limit));
                c = take();
                return n;
            }
            int n = 0;
            while (c >= '0' && c <= '9') {
                n = n * 10 + c - '0';
                check(n <= int(limit));
                c = take();
            }
            return n;
        };
        int width = number();
        if (width < 0) { left = true; width = -width; }
        int precision = -1;
        if (c == '.') { c = take(); precision = number(); }
        std::string modifier;
        if (c == 'h' || c == 'l' || c == 'z' || c == 'j' || c == 't') {
            modifier += c;
            c = take();
            if ((c == 'h' || c == 'l') && modifier[0] == c) {
                modifier += c;
                c = take();
            }
        }
        std::string prefix, text;
        if (secure && c == 'n') throw GuestFormatConstraint{};
        if (c == 's' || c == 'c') {
            require(!alternate && !sign && (modifier.empty() || (c == 's' && modifier == "l")));
            zero = false;
            const auto p = next();
            const size_t bytes = precision < 0 ? limit : size_t(precision);
            if (c == 'c') {
                require(precision < 0);
                text.push_back(char(uint8_t(p)));
            } else if (!p && secure) throw GuestFormatConstraint{};
            else if (!p) text.assign("(null)", std::min<size_t>(6, bytes));
            else if (modifier.empty()) {
                for (size_t i = 0; precision < 0 || i < bytes; ++i) {
                    check(i < limit);
                    char ch{};
                    read(p, i, ch);
                    if (!ch) break;
                    text.push_back(ch);
                }
            } else {
                size_t i = 0;
                auto unit = [&] {
                    check(i < limit);
                    uint16_t ch{};
                    read(p, 2 * i++, ch);
                    return uint32_t(ch);
                };
                while (precision < 0 || text.size() < bytes) {
                    uint32_t ch = unit();
                    if (!ch) break;
                    if (ch >= 0xd800 && ch <= 0xdfff) {
                        const auto low = ch >= 0xdc00 ? 0u : unit();
                        if (low < 0xdc00 || low > 0xdfff)
                            throw std::runtime_error("invalid_scoped_printf_encoding");
                        ch = 0x10000 + (ch - 0xd800) * 1024 + low - 0xdc00;
                    }
                    const unsigned tail = ch < 128 ? 0 : ch < 2048 ? 1 : ch < 65536 ? 2 : 3;
                    if (text.size() + tail + 1 > bytes) { check(precision >= 0); break; }
                    constexpr uint8_t lead[]{0, 0xc0, 0xe0, 0xf0};
                    text.push_back(char(lead[tail] | (ch >> (6 * tail))));
                    for (unsigned j = tail; j; --j)
                        text.push_back(char(0x80 | ((ch >> (6 * (j - 1))) & 63)));
                }
            }
        } else if (c == 'f' || c == 'e' || c == 'g') {
            require(!alternate && (modifier.empty() || modifier == "l"));
            const auto value = std::bit_cast<double>(next(true));
            const auto digits = precision < 0 ? 6 : precision;
            char buf[limit + 1];
            const auto magnitude = std::fabs(value);
            const int n = c == 'f' ? std::snprintf(buf, sizeof(buf), "%.*f", digits, magnitude)
                        : c == 'e' ? std::snprintf(buf, sizeof(buf), "%.*e", digits, magnitude)
                                   : std::snprintf(buf, sizeof(buf), "%.*g", digits, magnitude);
            check(n >= 0 && n <= int(limit));
            text.assign(buf, size_t(n));
            if (!std::isfinite(value)) zero = false;
            if (std::signbit(value)) prefix = "-";
            else if (sign) prefix = sign;
        } else {
            const bool decimal = c == 'd' || c == 'i';
            const bool hex = c == 'x' || c == 'X' || c == 'p';
            require((decimal || hex || c == 'u' || c == 'o') && (c != 'p' || modifier.empty()));
            const unsigned bits = c == 'p' ? 64 : modifier.empty() ? 32 :
                                  modifier == "h" ? 16 : modifier == "hh" ? 8 : 64;
            const auto mask = UINT64_MAX >> (64 - bits);
            auto value = next() & mask;
            if (decimal && (value & (uint64_t{1} << (bits - 1)))) {
                prefix = "-";
                value = (0 - value) & mask;
            } else if (decimal && sign) prefix = sign;
            if (value && alternate && (c == 'x' || c == 'X')) prefix = c == 'X' ? "0X" : "0x";
            if (precision >= 0) zero = false;
            if (value || precision != 0) {
                char buf[24];
                const auto result = std::to_chars(buf, buf + sizeof(buf), value, hex ? 16 : c == 'o' ? 8 : 10);
                text.assign(buf, result.ptr);
                if (c == 'X') for (auto& digit : text) if (digit >= 'a') digit -= 32;
            }
            if (precision > int(text.size())) text.insert(0, size_t(precision) - text.size(), '0');
            if (alternate && c == 'o' && !text.starts_with('0')) text.insert(0, 1, '0');
        }
        const auto length = prefix.size() + text.size();
        const auto padded = std::max(size_t(width), length);
        check(padded <= limit - out.size());
        if (!left && !zero) out.append(padded - length, ' ');
        out += prefix;
        if (!left && zero) out.append(padded - length, '0');
        out += text;
        if (left) out.append(padded - length, ' ');
    }
    const auto length = out.size();
    const auto capacity = source == FormatSource::direct ? limit + 1 : source == FormatSource::discard ? 0 : r.rsi;
    if (source == FormatSource::secure_direct && length >= capacity) throw GuestFormatConstraint{};
    if (capacity) {
        out.resize(std::min<uint64_t>(length, capacity - 1));
        if (out.size() >= overlap) throw std::runtime_error("snprintf_overlap");
        if (!r.rdi || r.rdi > UINT64_MAX - out.size() ||
            memory.write(r.rdi, {reinterpret_cast<const uint8_t*>(out.c_str()), out.size() + 1}) != cpu::CopyResult::ok)
            throw std::runtime_error("fallback_format_write_denied");
    }
    return length;
}

inline uint64_t scoped_vsnprintf(cpu::GuestMemory& memory, const cpu::Registers& r) {
    return scoped_format(memory, r, FormatSource::va_list);
}

// Both bounded secure forms clear the destination on a constraint violation
// and return the full length on truncation. Only vsnprintf_s takes a va_list.
inline uint64_t scoped_secure_snprintf(cpu::GuestMemory& memory, const cpu::Registers& r, FormatSource source) {
    if (!r.rdi || !r.rsi || r.rsi > INT64_MAX) return UINT32_MAX;
    if (r.rdx && (source == FormatSource::secure_bounded_direct || r.rcx)) {
        try { return scoped_format(memory, r, source); }
        catch (const GuestFormatConstraint&) {}
    }
    if (memory.write(r.rdi, std::array<uint8_t, 1>{}) != cpu::CopyResult::ok)
        throw std::runtime_error("fallback_format_write_denied");
    return UINT32_MAX;
}
}
