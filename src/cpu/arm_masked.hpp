#pragma once
#include "arm_moves.hpp"

namespace ps5::cpu::arm_native::fp {
// Mask loads stage the complete result (including zeroed inactive lanes).
// Stores retain only grants for active lanes until every one has succeeded.
// The serialized owner keeps each ordinary RAM grant valid for this step.
template<unsigned Size, bool Wide, bool Write>
inline bool masked_transfer(auto& m, uint64_t address, unsigned reg, unsigned mask) {
    static_assert(Size == 4 || Size == 8);
    constexpr unsigned width = Wide ? 32 : 16;
    uint8_t data[width]{};
    uint8_t* targets[width / Size]{};
    if constexpr (Write) store<Wide>(m, data, reg);
    for (unsigned offset = 0; offset < width; offset += Size) {
        const auto* bank = offset < 16 ? m.xmm : m.high;
        if (!(bank[16 * mask + offset % 16 + Size - 1] & 0x80)) continue;
        const auto lane = address + offset;
        if (lane < address) return false;
        auto* p = m.template ram<Write>(lane, Size);
        if (!p) return false;
        if constexpr (Write) targets[offset / Size] = p;
        else std::memcpy(data + offset, p, Size);
    }
    if constexpr (Write) {
        for (unsigned i = 0; i < width / Size; ++i)
            if (targets[i]) std::memcpy(targets[i], data + i * Size, Size);
    } else load<Wide>(m, reg, data);
    return true;
}
}
