#pragma once

#include <cstdint>

namespace ps5::gpu {
// VideoOut SubmitFlip accepts slots 0..15. Negative indices are special flips.
inline constexpr uint32_t video_slot_count = 16;
inline constexpr bool valid_video_range(uint64_t start, uint64_t count) {
    return count && start < video_slot_count && count <= video_slot_count - start;
}
}
