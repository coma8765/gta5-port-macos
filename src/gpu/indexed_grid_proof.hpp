#pragma once

#include "gpu/indexed_grid_images.hpp"

namespace ps5::gpu {
struct IndexedGridLaunch {
    Word threads_x;

    bool fits(size_t execution_width, size_t pipeline_threads, size_t device_x) const {
        return execution_width == 32 && threads_x <= pipeline_threads && threads_x <= device_x;
    }
};

// AnyPS5 7251c7a8 Dispatch.cpp: 0x41 counts groups, disables partial
// groups and leaves the wave32 bit clear. The indexed compiler lowers
// two wave64 lanes per host thread into one-dimensional SIMD32 groups.
inline IndexedGridLaunch indexed_grid_launch(const GridStep& grid,
        std::span<const Word> groups, std::span<const Word> local, std::span<const Word> host,
        Word control, Word multiplier, Word subgroup, bool full_subgroups, bool thread_limit) {
    if (grid.control != 0x41 || control != grid.control || multiplier != 1 || subgroup != 32 ||
        full_subgroups || thread_limit ||
        !std::ranges::equal(groups,std::array{grid.x,grid.y,grid.z}))
        throw Error{"indexed_grid_identity",grid.offset};
    if (local.size()!=3 || host.size()!=3 || host[1]!=1 || host[2]!=1)
        throw Error{"unsupported_grid_local_size",grid.offset};
    // For the square four-wave launch the compiler reconstructs X and Y
    // from both guest lanes of each host invocation, flattening X first.
    const bool four_waves = local[2]==1 && ((local[0]==256 && local[1]==1) ||
                                            (local[0]==16 && local[1]==16));
    const Word threads = four_waves ? 256 : 64;
    Word remaining = threads;
    for (Word i=0; i<3; ++i) {
        const auto reg = register_value(grid.registers,0x2e07+i);
        if (!reg) throw Error{"missing_indexed_compute_user",grid.offset};
        if (!local[i] || local[i]!=(*reg & 0xffff) || remaining % local[i])
            throw Error{"unsupported_grid_local_size",grid.offset};
        remaining /= local[i];
    }
    if (remaining!=1 || host[0]!=threads/2)
        throw Error{"unsupported_grid_local_size",grid.offset};
    // Keep the single-wave path's total guest invocation budget.
    constexpr Word max_invocations = 64u << 20;
    if (!grid.x || !grid.y || !grid.z ||
        uint64_t(grid.x)*grid.y > max_invocations/threads/grid.z)
        throw Error{"unsupported_grid_size",grid.offset};
    return {host[0]};
}

// The renderer records only the authenticated binding requests. Commit
// derives addresses and permissions again from the freshly reduced grid.
struct IndexedGridProof {
    size_t offset;
    std::vector<IndexedComputeAccess> accesses;
    std::optional<std::array<Word,8>> image;
    std::vector<IndexedGridImage> images{};
    // Packet offsets are local to a physical command buffer.
    Address segment{};
};

struct IndexedGridHazards {
    void acquire() {
        reads.clear();
        writes.clear();
    }

    void validate(const IndexedComputeBuffers& buffers, const std::optional<IndexedComputeImage>& image,
                  size_t offset, const IndexedGridViews& views = {}) {
        auto check = [&](BufferRange r, bool write) {
            check_resource_range(r.address,r.bytes);
            auto overlaps = [r](BufferRange other) {
                return r.address < other.address ? other.address - r.address < r.bytes :
                                                   r.address - other.address < other.bytes;
            };
            if (std::ranges::any_of(writes,overlaps) || (write && std::ranges::any_of(reads,overlaps)))
                throw Error{"missing_indexed_acquire",offset,r.address,r.bytes,"resource"};
        };
        // Check only previous grids. A read/write V# in one grid is valid.
        // A failed check leaves the earlier hazard history intact.
        if (buffers.eud.bytes) check(buffers.eud,false);
        for (auto r : buffers.reads) check(r,false);
        for (auto w : buffers.writes) check(w,true);
        if (image) check(image->range,true);
        for (auto r : views.reads) check(r,false);
        for (auto w : views.writes) check(w,true);
        reads.insert(reads.end(),views.reads.begin(),views.reads.end());
        writes.insert(writes.end(),views.writes.begin(),views.writes.end());
        if (buffers.eud.bytes) reads.push_back(buffers.eud);
        reads.insert(reads.end(),buffers.reads.begin(),buffers.reads.end());
        writes.insert(writes.end(),buffers.writes.begin(),buffers.writes.end());
        if (image) writes.push_back(image->range);
    }

private:
    std::vector<BufferRange> reads, writes;
};
}
