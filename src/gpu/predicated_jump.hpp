#pragma once
#include <cstdint>
#include <span>
#include <stdexcept>

namespace ps5::gpu {
struct PredicatedJump {
    uint64_t predicate, child;
    uint32_t count;
};

// AnyPS5 7251c7a8 Command/src/Control.cpp and Driver/Queues/Submission.cpp.
// Accept only a graphics call guarded by a nonzero u64, then disable.
// The executor must check ownership and sample the predicate in queue order.
inline PredicatedJump decode_predicated_jump(std::span<const uint32_t> words) {
    if (words.size() != 12 || words[0] != 0xc0022000 || words[1] != 0x31100 ||
        words[4] != 0xc0023f01 || (words[7] & 0xfff00000u) != 0x0f200000 ||
        words[8] != 0xc0022000 || words[9] != 0x1100 || words[10] || words[11])
        throw std::runtime_error("invalid_scoped_jump");

    const uint64_t predicate = words[2] | (uint64_t(words[3]) << 32);
    const uint64_t child = words[5] | (uint64_t(words[6]) << 32);
    const uint32_t count = words[7] & 0xfffffu;
    // Require canonical IB address bits instead of silently masking aliases.
    if (!predicate || predicate % 16 || !child || child % 4 || !count ||
        child > (uint64_t{1} << 48) - count * sizeof(uint32_t))
        throw std::runtime_error("invalid_scoped_jump");
    return {predicate, child, count};
}

}
