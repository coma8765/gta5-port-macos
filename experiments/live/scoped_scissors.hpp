#pragma once
#include <array>
#include <cstdint>
#include <utility>

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8 Execution/include/QueueState.hpp BuildInitialContextRegisters.
// The scoped queue preserves these defaults across submissions. Explicit
// clipping within the stream must still cover the entire Metal attachment.
inline constexpr std::array<std::pair<uint32_t, uint32_t>,5> initial_scissors{{
    {0x80,0}, {0x81,0x80000000}, {0x82,0x40004000},
    {0x90,0x80000000}, {0x91,0x40004000}
}};
}
