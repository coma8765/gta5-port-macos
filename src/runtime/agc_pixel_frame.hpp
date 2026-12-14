#pragma once
#include "ps5/cpu.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// Both the SH reservation and its payload lookup retain these three frames.
// Only pair each direct resource writer with its own enclosing call site.
inline bool valid_pixel_frame(cpu::Engine& engine, uint64_t sp, uint64_t bias, uint64_t expected_outer = 0) {
    static_assert(std::endian::native == std::endian::little);
    if (!sp || sp > UINT64_MAX - 0x128 || bias > UINT64_MAX - 0x261637) return false;
    auto matches = [&](uint64_t offset, uint64_t parent, uint64_t resume) {
        std::array<uint8_t, 16> data{};
        return engine.memory().read(sp + offset, data) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint64_t, 2>>(data) == std::array<uint64_t, 2>{parent, resume};
    };
    if (!matches(0xf8, sp + 0x128, bias + 0x261637)) return false;
    auto writer = [&](uint64_t inner, uint64_t outer) {
        return (!expected_outer || expected_outer == bias + outer) &&
               matches(0x68, sp + 0xa8, bias + inner) &&
               matches(0xa8, sp + 0xf8, bias + outer);
    };
    return writer(0x25ae3, 0x1d434) || writer(0x256e3, 0x1d46d) || writer(0x255e3, 0x1d4a3);
}
}
