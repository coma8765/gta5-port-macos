#pragma once
#include "indexed_clear.hpp"
#include "indexed_fills.hpp"
#ifdef __APPLE__
#include "indexed_array_copy.hpp"
#include "indexed_scatter.hpp"
#endif

namespace ps5::gpu {
#ifdef __APPLE__
inline bool indexed_array_grid(const GridStep& grid) {
    return register_value(grid.registers,0x2e13) == 0xb9c &&
           register_value(grid.registers,0x2e43) == 0x91b003ac;
}
#endif
// A standalone grid needs a complete graphics-queue release and no
// presentation event. This selects the scatter validator only. Its code,
// inputs and grid are authenticated again in execution and publication.
inline bool standalone_indexed_grid(const IndexedQueue& queue) {
    if (queue.steps.empty()) return false;
    const auto* end = std::get_if<SyncStep>(&queue.steps.back());
    if (!end || end->kind != SyncStep::release || !end->address ||
        end->mask != UINT64_MAX || end->timestamp) return false;
    const GridStep* found = nullptr;
    for (const auto& step : queue.steps) {
        if (auto* sync = std::get_if<SyncStep>(&step)) {
            if (sync->kind == SyncStep::blank_flip) return false;
            continue;
        }
        if (found) return false;
        found = std::get_if<GridStep>(&step);
        if (!found || register_value(found->registers,0x2e13) != 0xa0) return false;
    }
    return found != nullptr;
}

// The register layout selects a validator. That validator must still
// authenticate the complete bound program and every referenced view.
inline Resource indexed_grid(const SubmissionCapture& capture, const GridStep& grid,
                             std::span<const Snapshot> current) {
#ifdef __APPLE__
    const auto layout = register_value(grid.registers, 0x2e13);
    if (layout == 0xb9c) return indexed_copy_2d(capture,grid,current);
    if (layout == 0xa0) return indexed_scatter(capture,grid,current);
#endif
    return indexed_clear(capture,grid,current);
}

// Recompute the permitted output from the paused, freshly reduced grid.
// No byte supplied by the renderer chooses a publication address.
inline BufferRange indexed_grid_extent(const SubmissionCapture& capture, const GridStep& grid,
                                       std::span<const Snapshot> initial) {
#ifdef __APPLE__
    const auto layout = register_value(grid.registers, 0x2e13);
    if (layout == 0xb9c) return indexed_copy_2d_extent(capture,grid,initial);
    if (layout == 0xa0) return indexed_scatter_extent(capture,grid,initial);
#endif
    std::array<Word,8> image;
    for (Word j=0; j<image.size(); ++j) {
        auto word = register_value(grid.registers,0x2e40+j);
        if (!word) throw Error{"missing_indexed_clear_register",grid.offset,0x2e40+j};
        image[j] = *word;
    }
    return indexed_clear_extent(image);
}
}
