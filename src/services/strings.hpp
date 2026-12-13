#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <algorithm>

namespace ps5::services {
// https://github.com/zecoxao/sce_symbols/blob/2883963a0a514ba6e77407a08ef4730a65e88254/aerolib.csv
inline constexpr auto strlcpy_nid = "SfQIZcqvvms";

inline bool strlcpy_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, strlcpy_nid);
}

// https://man.openbsd.org/strlcpy.3
// The offline profile bounds both the scan (including NUL) and capacity.
// Read exactly through the terminator, even when the copy will truncate.
// Publish only the copied prefix and NUL in one checked guest write.
inline uint64_t guest_strlcpy(cpu::GuestMemory& memory, uint64_t dst, uint64_t src, uint64_t capacity) {
    constexpr size_t limit = 4096;
    if (capacity > limit) throw std::runtime_error("strlcpy_limit");
    if (!src) throw std::runtime_error("strlcpy_read_denied");
    std::array<uint8_t, limit> bytes;
    size_t length = 0;
    for (; length < limit; ++length) {
        if (src > UINT64_MAX - length ||
            memory.read(src + length, {bytes.data() + length, 1}) != cpu::CopyResult::ok)
            throw std::runtime_error("strlcpy_read_denied");
        if (!bytes[length]) break;
    }
    if (length == limit) throw std::runtime_error("strlcpy_unterminated");
    if (!capacity) return length;
    if (!dst) throw std::runtime_error("strlcpy_write_denied");
    const auto copied = std::min<uint64_t>(length, capacity - 1);
    if (dst >= src ? dst - src <= length : src - dst <= copied)
        throw std::runtime_error("strlcpy_overlap");
    bytes[copied] = 0;
    if (memory.write(dst, {bytes.data(), copied + 1}) != cpu::CopyResult::ok)
        throw std::runtime_error("strlcpy_write_denied");
    return length;
}
}
