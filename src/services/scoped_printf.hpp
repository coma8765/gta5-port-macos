#pragma once
#include "ps5/cpu.hpp"

#include <bit>
#include <charconv>
#include <string_view>

namespace ps5::services {
inline constexpr std::string_view scoped_printf_nid = "hcuQgD53UxM";

// Discard output. AnyPS5 7251c7a8 libc/src/Formatting.cpp routes %p to
// include/WindowsFormatting.hpp::FormatPointer: hex digits without a prefix,
// including a single digit for null. Never dereference a pointer argument.
inline uint64_t scoped_printf(cpu::GuestMemory& memory, const cpu::Registers& r) {
    if (r.rax & 0xff) throw std::runtime_error("unsupported_scoped_printf_arguments");
    const std::array args{r.rsi, r.rdx, r.rcx, r.r8, r.r9};
    size_t used = 0;
    uint64_t length = 0;
    bool percent = false, wide = false;
    for (uint64_t i = 0; i < 4096; ++i) {
        uint8_t byte{};
        if (!r.rdi || r.rdi > UINT64_MAX - i ||
            memory.read(r.rdi + i, {&byte, 1}) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_printf_read_denied");
        if (percent) {
            if (!wide && byte == 'l') {
                wide = true;
                continue;
            }
            if (!wide && byte == '%') ++length;
            else if (byte == 's' && used < args.size()) {
                const auto address = args[used++];
                if (!address) length += 6; // (null)
                else if (wide) {
                    // Guest UTF-16, console UTF-8 byte count. Never copy output to the host.
                    unsigned n = 0;
                    auto unit = [&]() {
                        if (n == 4096) throw std::runtime_error("scoped_printf_unterminated");
                        const unsigned offset = 2 * n++;
                        std::array<uint8_t, 2> bytes{};
                        if (address > UINT64_MAX - offset - 1 ||
                            memory.read(address + offset, bytes) != cpu::CopyResult::ok)
                            throw std::runtime_error("scoped_printf_read_denied");
                        return bytes[0] | (bytes[1] << 8);
                    };
                    while (const int c = unit()) {
                        if (c >= 0xd800 && c <= 0xdfff) {
                            if (c >= 0xdc00 || (unit() & 0xfc00) != 0xdc00)
                                throw std::runtime_error("invalid_scoped_printf_encoding");
                            length += 4;
                        } else length += c < 128 ? 1 : c < 2048 ? 2 : 3;
                    }
                } else for (unsigned n = 0; ; ++n) {
                    if (n == 4096) throw std::runtime_error("scoped_printf_unterminated");
                    uint8_t c{};
                    if (address > UINT64_MAX - n ||
                        memory.read(address + n, {&c, 1}) != cpu::CopyResult::ok)
                        throw std::runtime_error("scoped_printf_read_denied");
                    if (!c) break;
                    ++length;
                }
            } else if (!wide && byte == 'p' && used < args.size()) {
                const auto value = args[used++];
                length += value ? (std::bit_width(value) + 3) / 4 : 1;
            } else if ((byte == 'd' || byte == 'i' || byte == 'u') && used < args.size()) {
                // Guest long is 64-bit. Formatting.cpp:184 widens it on LLP64.
                const auto raw = args[used++];
                char buf[24];
                auto digits = [&](auto n) { return std::to_chars(buf, buf + sizeof(buf), n).ptr - buf; };
                if (byte == 'u') length += digits(wide ? raw : uint32_t(raw));
                else length += digits(wide ? std::bit_cast<int64_t>(raw) : std::bit_cast<int32_t>(uint32_t(raw)));
            } else throw std::runtime_error("unsupported_scoped_printf_format");
            wide = percent = false;
        } else if (!byte) return length;
        else if (byte == '%') percent = true;
        else ++length;
    }
    throw std::runtime_error("scoped_printf_unterminated");
}
}
