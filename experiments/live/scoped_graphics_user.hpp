#pragma once

#include <cstdint>
#include <span>

namespace ps5::runtime::live_profile {
// SET_SH_REG can update any contiguous subset of one graphics user bank.
// Keep the same 32-slot bounds as ScopedQueueRegisters.
inline bool scoped_graphics_user_write(std::span<const uint32_t> p) {
    if (p.size() < 3 || (p[0] & 0xc000ffffu) != 0xc0007600 ||
        p.size() != 2 + ((p[0] >> 16) & 0x3fff)) return false;
    for (auto base : {0xcu, 0x8cu})
        if (p[1] >= base && p[1] < base + 32 && p.size() - 2 <= base + 32 - p[1])
            return true;
    return false;
}
}
