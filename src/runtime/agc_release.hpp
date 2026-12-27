#pragma once
#include "ps5/cpu.hpp"
#include <array>
#include <bit>
#include <span>
#include <stdexcept>

namespace ps5::runtime::release {
using ReleaseBytes = std::array<uint8_t, 8>;
struct ReleaseWrite {
    uint64_t address, value;
    ReleaseBytes before;
    bool timestamp;
};

inline void publish_releases(std::span<const ReleaseWrite> writes, auto&& store) {
    size_t attempted = 0;
    try {
        for (const auto& entry : writes) {
            ++attempted; // A throwing engine write may already have touched the label.
            if (store(entry.address, std::bit_cast<ReleaseBytes>(entry.value)) != cpu::CopyResult::ok)
                throw std::runtime_error("scoped_release_write_failed");
        }
    } catch (...) {
        bool restored = true;
        while (attempted) {
            const auto& undo = writes[--attempted];
            try {
                if (store(undo.address, undo.before) != cpu::CopyResult::ok) restored = false;
            } catch (...) {
                restored = false; // Still try to restore earlier writes.
            }
        }
        if (!restored) throw std::runtime_error("scoped_release_rollback_failed");
        throw;
    }
}

// AnyPS5 7251c7a8 libSceAgcDriver/Execution/src/Pm4.cpp, ReleaseMemValue
// and DecodeLabelWrite. Scoped queues have no outstanding work. Only
// timestamp and immediate releases without interrupts can retire inline.
inline bool inline_release(const uint32_t* p) {
    // Event 0x28, index 5, no GCR operations, memory destination.
    // Cache policy does not alter the label value on shared host memory.
    return p[0] == 0xc0064900 && (p[1] & ~0x06000000u) == 0x528 &&
           (p[2] == (3u << 29) || p[2] == (2u << 29)) && !p[7];
}
}
