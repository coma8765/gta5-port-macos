#pragma once
#include "gpu/predicated_jump.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile {

using ScopedPredicatedJump = gpu::PredicatedJump;
inline ScopedPredicatedJump scoped_predicated_jump(std::span<const uint32_t> words) {
    return gpu::decode_predicated_jump(words);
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
