#pragma once
#include "gpu/commands.hpp"

#include <algorithm>

namespace ps5::gpu {
// Compare overlapping guest bytes in little-endian order, including ranges
// ending at UINT64_MAX. No one-past guest address or temporary copy is needed.
inline void check_alias(Address a, const auto& left, Address b, const auto& right,
                        std::size_t index) {
    const auto start = std::max(a, b);
    const auto x = start - a, y = start - b;
    const auto left_size = std::span(left).size_bytes(), right_size = std::span(right).size_bytes();
    if (x >= left_size || y >= right_size) return;
    auto byte = [](const auto& data, std::size_t offset) {
        constexpr auto size = sizeof(data[0]);
        return uint8_t(data[offset / size] >> (8 * (offset % size)));
    };
    const auto overlap = std::min(left_size - x, right_size - y);
    for (std::size_t i = 0; i < overlap; ++i)
        if (byte(left, x + i) != byte(right, y + i))
            throw Error{"snapshot_conflict", index, start + i, 1};
}
}
