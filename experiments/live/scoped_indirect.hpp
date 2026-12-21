#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile {

struct ScopedPredicatedJump {
    uint64_t predicate, child;
    uint32_t count;
};

// AnyPS5 7251c7a8 Command/src/Control.cpp and Driver/Queues/Submission.cpp.
// Accept only a graphics call guarded by a nonzero u64, then disable.
// The executor must check ownership and sample the predicate in queue order.
inline ScopedPredicatedJump scoped_predicated_jump(std::span<const uint32_t> words) {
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

// Structural preflight only. Each executed packet still needs its usual
// opcode-specific validation. Never interpret payload words as headers.
inline void validate_scoped_jump_child(std::span<const uint32_t> words) {
    if (words.empty() || words.size() > 0xfffff)
        throw std::runtime_error("invalid_scoped_jump_child");
    while (!words.empty()) {
        const uint32_t header = words.front();
        if ((header >> 30) == 2 || header == 0xffff1000u) {
            words = words.subspan(1);
            continue;
        }
        const uint32_t opcode = (header >> 8) & 0xff;
        const uint32_t flags = header & 0xff;
        const std::size_t length = ((header >> 16) & 0x3fff) + 2;
        if ((header >> 30) != 3 || length > words.size() || (flags & 1) ||
            opcode == 0x20 || opcode == 0x22 || opcode == 0x33 || opcode == 0x3f ||
            opcode == 0x59 || (opcode == 0x10 && (flags == 0x18 || flags == 0x5c)))
            throw std::runtime_error("invalid_scoped_jump_child");
        words = words.subspan(length);
    }
}

} // namespace ps5::runtime::live_profile
