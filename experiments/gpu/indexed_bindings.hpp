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

// The planner proves consecutive draws with no intervening effects, target
// reads or aliasing inputs. Requests and compiled modules referenced by
// inputs must outlive this synchronous call. No guest storage is published.
struct RetainedIndexedDraw {
    IndexedAttachment target;
    IndexedBatchItem item;
    NSDictionary* vertex_abi;
    IndexedBindingInputs inputs;
};

std::vector<uint8_t> replay_retained_indexed_batch(id<MTLCommandQueue>,
    std::span<const uint8_t> initial, std::span<const RetainedIndexedDraw>);
}
