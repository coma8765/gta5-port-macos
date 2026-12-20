#pragma once
#include "ps5/cpu.hpp"

#include <bit>
#include <string_view>

namespace ps5::services {
inline constexpr std::string_view scoped_printf_nid = "hcuQgD53UxM";

// Discard output. AnyPS5 7251c7a8 libc/src/Formatting.cpp routes %p to
// include/WindowsFormatting.hpp::FormatPointer: hex digits without a prefix,
// including a single digit for null. Never dereference a pointer argument.
inline uint64_t scoped_printf(cpu::GuestMemory& memory, const cpu::Registers& r) {
    if (r.rax & 0xff) throw std::runtime_error("unsupported_scoped_printf_arguments");
    const std::array pointers{r.rsi, r.rdx};
    size_t used = 0;
    uint64_t length = 0;
    bool percent = false;
    for (uint64_t i = 0; i < 4096; ++i) {
        uint8_t byte{};
        if (!r.rdi || r.rdi > UINT64_MAX - i ||
            memory.read(r.rdi + i, {&byte, 1}) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_printf_read_denied");
        if (percent) {
            if (byte == '%') ++length;
            else if (byte == 'p' && used < pointers.size()) {
                const auto value = pointers[used++];
                length += value ? (std::bit_width(value) + 3) / 4 : 1;
            } else throw std::runtime_error("unsupported_scoped_printf_format");
            percent = false;
        } else if (!byte) return length;
        else if (byte == '%') percent = true;
        else ++length;
    }
    throw std::runtime_error("scoped_printf_unterminated");
}
}
