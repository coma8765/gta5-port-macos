#pragma once
#include "indexed_batch.hpp"
#include "gpu/indexed_resources.hpp"

namespace ps5::gpu {
// The importer authenticates the functions, modules and ABI dictionaries
// together. Raster and attachment state remain the pass planner's job.
// All binding data, including indices and layout, is derived here.
std::vector<uint8_t> replay_bound_indexed_batch(id<MTLCommandQueue>, const IndexedAttachment&,
    std::span<const uint8_t> initial, IndexedBatchItem, NSDictionary* vertex_abi,
    const IndexedBindingInputs&);
}
