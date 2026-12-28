#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// The proven coordinate expressions shift each XY group ID by three.
// DISPATCH_DIRECT supplies group counts. The XYZ comparisons mask lanes
// beyond the actual texel extent in the last group on each axis.
// Fourteen user SGPRs, XYZ group IDs and XY local IDs.
inline constexpr uint32_t copy_resource2 = (14u << 1) | 0xb80;
inline constexpr std::array<uint32_t,3> copy_local_threads{8,8,1};

inline uint32_t validate_copy_extent(std::span<const uint32_t> c, std::span<const uint32_t> grid,
        uint32_t source_width, uint32_t source_height, uint32_t target_width,
        uint32_t target_height, uint32_t layers, bool array,
        const char* error = "invalid_scoped_copy_extent") {
    auto fits = [](uint32_t origin, uint32_t extent, uint32_t size) {
        return extent && origin < size && extent <= size - origin;
    };
    if (c.size() != 12 || grid.size() != 3 ||
        !fits(c[4], c[8], source_width) || !fits(c[5], c[9], source_height) ||
        !fits(c[0], c[8], target_width) || !fits(c[1], c[9], target_height) ||
        !layers || (array && c[2] >= layers) || c[10] != 1 ||
        grid[0] != 1 + (c[8]-1)/copy_local_threads[0] ||
        grid[1] != 1 + (c[9]-1)/copy_local_threads[1] || grid[2] != 1)
        throw std::runtime_error(error);
    return array ? c[2] : 0;
}

// The journal publishes a complete slice, including untouched padding.
// Other array layers may share storage with the source.
inline void validate_copy_ranges(uint64_t source, size_t source_size, uint64_t output,
        size_t output_size, uint64_t constants, uint64_t descriptor,
        const char* error = "invalid_scoped_copy_overlap") {
    auto aliases_output = [&](uint64_t base, size_t size) {
        return base < output ? output - base < size : base - output < output_size;
    };
    if (aliases_output(source, source_size) || aliases_output(constants, 48) ||
        aliases_output(descriptor, 32))
        throw std::runtime_error(error);
}
}
