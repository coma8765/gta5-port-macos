#pragma once
#include "ps5/cpu.hpp"
#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>

namespace ps5::services {
// Extended ScopedMedia request states. 4 = cancelled before submission,
// 5 = cancelled in flight, 6 = completed signed out. Repeated polls
// preserve the result. Never materialize credentials or contact a server.
inline uint32_t batch3_auth_state(uint8_t state, size_t operation, cpu::GuestMemory& m,
                                  const cpu::Registers& r) {
    constexpr uint32_t invalid = 0x80550301, aborted = 0x80550304;
    if (state > 6) throw std::runtime_error("invalid_np_auth_state");
    if (operation == 1) return state == 4 ? aborted : invalid;
    if (state == 4) return 0x80550307;
    const auto result = state == 5 ? aborted : 0x80550006u;
    if (!r.rsi || r.rsi > UINT64_MAX-3 ||
        m.write(r.rsi, std::bit_cast<std::array<uint8_t,4>>(result)) != cpu::CopyResult::ok)
        return invalid;
    return 0;
}
}
