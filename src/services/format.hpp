#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <algorithm>

namespace ps5::services {
// https://github.com/zecoxao/sce_symbols/blob/2883963a0a514ba6e77407a08ef4730a65e88254/aerolib.csv
inline constexpr auto swprintf_nid = "nJz16JE1txM";
inline bool swprintf_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, swprintf_nid);
}

inline constexpr auto snprintf_nid = "eLdDw6l0-bU";

inline bool snprintf_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, snprintf_nid);
}

// SysV integer arguments RDI, RSI, RDX, RCX, R8. This profile supports
// exactly two plain %s conversions and no vector arguments (AL == 0).
// https://man.openbsd.org/snprintf.3
inline uint32_t guest_snprintf(cpu::GuestMemory& memory, uint64_t dst, uint64_t capacity,
                               uint64_t format, uint64_t first, uint64_t second, uint64_t rax) {
    constexpr size_t limit = 64;
    if (capacity > limit) throw std::runtime_error("snprintf_limit");
    if (rax & 0xff) throw std::runtime_error("unsupported_snprintf_arguments");

    // Stop at the first NUL, including at a page boundary. Never pass a
    // guest format or string to a host formatting function.
    auto read = [&](uint64_t address, size_t bound, auto consume) -> size_t {
        for (size_t i = 0; i < bound; ++i) {
            uint8_t byte{};
            if (!address || address > UINT64_MAX - i ||
                memory.read(address + i, {&byte, 1}) != cpu::CopyResult::ok)
                throw std::runtime_error("snprintf_read_denied");
            if (!byte) return i + 1;
            consume(byte);
        }
        throw std::runtime_error("snprintf_unterminated");
    };

    std::array<uint8_t, limit> literals{};
    size_t count{}, conversions{};
    bool percent{};
    const auto format_size = read(format, limit, [&](uint8_t byte) {
        if (percent) {
            if (byte != 's' || ++conversions > 2)
                throw std::runtime_error("unsupported_snprintf_format");
            percent = false;
        } else if (byte == '%') {
            percent = true;
        } else if (byte < 0x20 || byte > 0x7e) {
            throw std::runtime_error("unsupported_snprintf_format");
        }
        literals[count++] = byte;
    });
    if (percent || conversions != 2) throw std::runtime_error("unsupported_snprintf_format");

    // Keep at most the destination prefix but count the entire expansion,
    // even if the first argument alone would truncate the result.
    std::array<uint8_t, limit> output{};
    uint32_t length{};
    auto append = [&](uint8_t byte) {
        if (length + 1 < capacity) output[length] = byte;
        ++length;
    };
    const std::array args{first, second};
    std::array<size_t, 2> sizes{};
    size_t arg{};
    for (size_t i = 0; i < count; ++i) {
        if (literals[i] != '%') {
            append(literals[i]);
            continue;
        }
        sizes[arg] = read(args[arg], 4096, append);
        ++arg;
        ++i; // Already validated the following 's'.
    }
    if (!capacity) return length;
    const auto written = std::min<uint64_t>(capacity, length + 1);
    auto overlaps = [&](uint64_t src, size_t size) {
        return dst >= src ? dst - src < size : src - dst < written;
    };
    if (overlaps(format, format_size) || overlaps(first, sizes[0]) || overlaps(second, sizes[1]))
        throw std::runtime_error("snprintf_overlap");
    if (!dst || memory.write(dst, std::span(output).first(written)) != cpu::CopyResult::ok)
        throw std::runtime_error("snprintf_write_denied");
    return length;
}
}
