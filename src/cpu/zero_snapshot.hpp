#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace ps5::cpu {
// Only prefixes of this immutable block identify an all-zero expectation.
// A backend without this identity can always compare the actual bytes.
inline std::span<const uint8_t> zero_snapshot() {
    static constexpr std::array<uint8_t, 256u << 10> zeros{};
    return zeros;
}
} // namespace ps5::cpu
