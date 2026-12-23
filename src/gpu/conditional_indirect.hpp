#pragma once
#include "gpu/commands.hpp"

#include <optional>
#include <span>

namespace ps5::gpu {
struct ConditionalIndirect {
    Address address;
    Word words;
};

// AnyPS5 7251c7a8 Execution/src/Driver/Queues/Submission.cpp copySegment.
// Function zero always selects the first target. A nonempty target replaces
// the remainder of this segment. The caller owns range and recursion checks.
inline constexpr std::optional<ConditionalIndirect> decode_conditional_indirect(
        std::span<const Word> packet) noexcept {
    if (packet.size() != 14 || (packet[0] & 0xffffff01u) != 0xc00c3f00u)
        return std::nullopt;
    const auto mode = packet[1] & 3u;
    if ((mode != 1 && mode != 2) || (packet[1] & 0x700u)) return std::nullopt;
    return ConditionalIndirect{(packet[8] & ~3u) | (Address(packet[9] & 0xffffu) << 32),
                               packet[10] & 0xfffffu};
}
}
