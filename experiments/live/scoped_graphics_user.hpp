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

// A flip marker may precede queue user-data restoration. The writes have
// no work of their own. Shader programs and control registers are excluded.
inline bool scoped_queue_user_write(std::span<const uint32_t> p) {
    if (scoped_graphics_user_write(p)) return true;
    return p.size()>=3 && (p[0]&0xc000ffffu)==0xc0007600 &&
           p.size()==2+((p[0]>>16)&0x3fff) && p[1]>=0x240 && p[1]<0x250 &&
           p.size()-2<=0x250-p[1];
}
}
