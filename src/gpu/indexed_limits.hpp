#pragma once
#include <cstddef>

namespace ps5::gpu {
// Capture spans all passes in a submission. A single image and the write
// journal keep their own independent bounds.
inline constexpr size_t indexed_range_count_limit = 4096;
inline constexpr size_t indexed_range_payload_limit = 128u << 20;
inline constexpr size_t indexed_snapshot_payload_limit = 3 * indexed_range_payload_limit;
inline constexpr size_t indexed_ranges_limit = indexed_snapshot_payload_limit + 16 + 32 * indexed_range_count_limit;

struct IndexedSnapshotBudget {
    size_t remaining = indexed_snapshot_payload_limit;
    bool charge(size_t bytes) {
        if (bytes > indexed_range_payload_limit || bytes > remaining) return false;
        remaining -= bytes;
        return true;
    }
};
}
