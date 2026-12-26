#pragma once

#include "gpu/indexed_compute_image.hpp"

namespace ps5::gpu {
// The renderer records only the authenticated binding requests. Commit
// derives addresses and permissions again from the freshly reduced grid.
struct IndexedGridProof {
    size_t offset;
    std::vector<IndexedComputeAccess> accesses;
    std::optional<std::array<Word,8>> image;
};

struct IndexedGridHazards {
    void acquire() {
        reads.clear();
        writes.clear();
    }

    void validate(const IndexedComputeBuffers& buffers, const std::optional<IndexedComputeImage>& image,
                  size_t offset) {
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
        if (buffers.eud.bytes) reads.push_back(buffers.eud);
        reads.insert(reads.end(),buffers.reads.begin(),buffers.reads.end());
        writes.insert(writes.end(),buffers.writes.begin(),buffers.writes.end());
        if (image) writes.push_back(image->range);
    }

private:
    std::vector<BufferRange> reads, writes;
};
}
