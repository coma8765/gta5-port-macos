#pragma once
#include "ps5/cpu.hpp"
#include <algorithm>
#include <bit>
#include <cstdio>
#include <charconv>
#include <string>
#include <stdexcept>

namespace ps5::services {
// AnyPS5 7251c7a8 libc/src/FormattingWide.cpp FormatWideInto and
// vswprintf_nid_postfix. Copy the guest SysV va_list cursor, never pass
// guest format strings, pointers or argument lists to a host formatter.
namespace wide_detail {
inline uint32_t format(cpu::GuestMemory& memory, const cpu::Registers& r, bool direct) {
    constexpr size_t limit = 4096;
    auto read = [&]<class T>(uint64_t base, size_t off, T& value) {
        if (!base || base > UINT64_MAX - off - (sizeof(T) - 1) ||
            memory.read(base + off, {reinterpret_cast<uint8_t*>(&value), sizeof(T)}) != cpu::CopyResult::ok)
            throw std::runtime_error("fallback_format_read_denied");
    };
    struct Cursor { uint32_t gp, fp; uint64_t overflow, save; } args{};
    static_assert(sizeof(Cursor) == 24);
    bool ready = false;
    size_t argument = 0;
    auto next = [&](bool floating = false) {
        if (direct) {
            // SysV swprintf has three fixed GP arguments. Float arguments
            // require a vector bank that this service does not capture.
            if (floating) throw std::runtime_error("unsupported_swprintf_arguments");
            const auto i = argument++;
            if (i == 0) return r.rcx;
            if (i == 1) return r.r8;
            if (i == 2) return r.r9;
            uint64_t word{};
            read(r.rsp, (i - 2) * sizeof(word), word);
            return word;
        }
        if (!ready) {
            read(r.rcx, 0, args);
            if (args.gp > 48 || args.gp % 8) throw std::runtime_error("invalid_format_cursor");
            ready = true;
        }
        uint64_t value{};
        if (floating && (args.fp < 48 || args.fp % 16))
            throw std::runtime_error("invalid_format_fp_cursor");
        if (floating && args.fp < 176) {
            read(args.save, args.fp, value);
            args.fp += 16;
        } else if (!floating && args.gp < 48) {
            read(args.save, args.gp, value);
            args.gp += 8;
        } else {
            read(args.overflow, 0, value);
            args.overflow += 8;
        }
        return value;
    };
    size_t pos = 0;
    auto take = [&]() {
        if (pos == limit) throw std::runtime_error("fallback_format_limit");
        char16_t c{};
        read(r.rdx, pos++ * 2, c);
        return c;
    };
    std::u16string out;
    while (auto c = take()) {
        if (out.size() >= limit) throw std::runtime_error("fallback_format_limit");
        if (c != '%' || (c = take()) == '%') {
            out.push_back(c);
            continue;
        }
        bool left = false, zero = false;
        char16_t sign = 0;
        while (c == '-' || c == '+' || c == ' ' || c == '0') {
            if (c == '-') left = true;
            if (c == '0') zero = true;
            if (c == '+' || (c == ' ' && !sign)) sign = c;
            c = take();
        }
        auto number = [&]() -> int {
            if (c == '*') {
                c = take();
                int value = std::bit_cast<int32_t>(uint32_t(next()));
                if (value < -int(limit) || value > int(limit)) throw std::runtime_error("fallback_format_limit");
                return value;
            }
            int n = 0;
            while (c >= '0' && c <= '9') {
                n = n * 10 + c - '0';
                if (n > int(limit)) throw std::runtime_error("fallback_format_limit");
                c = take();
            }
            return n;
        };
        int field = number();
        if (field < 0) left = true;
        size_t width = field < 0 ? -field : field;
        int precision = -1;
        if (c == '.') {
            c = take();
            precision = number();
        }
        const bool wide = c == 'l' || c == 'z';
        if (wide) {
            bool is_long = c == 'l';
            c = take();
            if (is_long && c == 'l') c = take();
        }
        std::u16string text;
        if (c == 's') {
            const auto p = next();
            if (!p) text = std::u16string(u"(null)").substr(0, size_t(precision));
            else for (size_t i = 0;; ++i) {
                if (i == size_t(precision)) break;
                if (i == limit) throw std::runtime_error("fallback_format_limit");
                char16_t ch{};
                if (wide) read(p, 2 * i, ch);
                else {
                    uint8_t byte{};
                    read(p, i, byte);
                    if (byte >= 128) throw std::runtime_error("unsupported_format_encoding");
                    ch = byte;
                }
                if (!ch) break;
                text.push_back(ch);
            }
            if (!wide && text.empty()) width = 0;
        } else if (c == 'c') {
            auto value = next();
            if (!wide && uint8_t(value) >= 128) throw std::runtime_error("unsupported_format_encoding");
            text.push_back(wide ? char16_t(value) : uint8_t(value));
        } else if (c == 'f' || c == 'g' || c == 'e') {
            const auto value = std::bit_cast<double>(next(true));
            char buf[limit + 1];
            const int digits = precision < 0 ? 6 : precision;
            const int n = c == 'f' ? std::snprintf(buf, sizeof(buf), "%.*f", digits, value)
                        : c == 'e' ? std::snprintf(buf, sizeof(buf), "%.*e", digits, value)
                                   : std::snprintf(buf, sizeof(buf), "%.*g", digits, value);
            if (n < 0 || n > int(limit)) throw std::runtime_error("fallback_format_limit");
            text.assign(buf, buf + n);
            if (sign && !text.starts_with(u'-')) text.insert(0, 1, sign);
        } else if (c == 'd' || c == 'i' || c == 'u' || c == 'X' || c == 'x' || c == 'p') {
            auto raw = next();
            char buf[32];
            auto format = [&](auto value, int base) {
                auto result = std::to_chars(buf, buf + sizeof(buf), value, base);
                text.assign(buf, result.ptr);
            };
            if (c == 'd' || c == 'i')
                format(wide ? std::bit_cast<int64_t>(raw) : std::bit_cast<int32_t>(uint32_t(raw)), 10);
            else format(wide || c == 'p' ? raw : uint32_t(raw), c == 'u' ? 10 : 16);
            if (c == 'X') for (auto& digit : text) if (digit >= 'a') digit -= 32;
            if (precision >= 0) {
                zero = false;
                if (!precision && text == u"0") text.clear();
                size_t offset = text.starts_with(u'-');
                if (text.size() < size_t(precision) + offset)
                    text.insert(offset, size_t(precision) + offset - text.size(), u'0');
            }
            if ((c == 'd' || c == 'i') && sign && !text.starts_with(u'-')) text.insert(0, 1, sign);
        } else throw std::runtime_error("unsupported_wide_format_" + std::to_string(uint16_t(c)));
        if (width > text.size()) {
            bool pad_zero = zero && c != 's' && c != 'c';
            text.insert(left ? text.size() : size_t(pad_zero && !text.empty() && (text.front() == '-' || text.front() == '+' || text.front() == ' ')),
                        width - text.size(), pad_zero ? u'0' : u' ');
        }
        if (text.size() > limit - out.size()) throw std::runtime_error("fallback_format_limit");
        out += text;
    }
    if (r.rsi) {
        auto bytes = (std::min<uint64_t>(r.rsi - 1, out.size()) + 1) * 2;
        auto length = out.size();
        out.resize(bytes / 2 - 1);
        if (!r.rdi || r.rdi > UINT64_MAX - (bytes - 1) ||
            memory.write(r.rdi, {reinterpret_cast<const uint8_t*>(out.c_str()), bytes}) != cpu::CopyResult::ok)
            throw std::runtime_error("fallback_format_write_denied");
        return length < r.rsi ? uint32_t(length) : UINT32_MAX;
    }
    return out.empty() ? 0 : UINT32_MAX;
}
} // namespace wide_detail

inline uint32_t scoped_vswprintf(cpu::GuestMemory& memory, const cpu::Registers& r) {
    return wide_detail::format(memory, r, false);
}

inline uint32_t guest_swprintf(cpu::GuestMemory& memory, const cpu::Registers& r) {
    if (r.rax & 0xff) throw std::runtime_error("unsupported_swprintf_arguments");
    return wide_detail::format(memory, r, true);
}
}
