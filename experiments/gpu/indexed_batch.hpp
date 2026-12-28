#pragma once

#import <Metal/Metal.h>
#include "gpu/indexed_attachment.hpp"
#include "gpu/raster.hpp"
#include <functional>

namespace ps5::gpu {
// Synchronous Metal boundary. The pack importer must authenticate both
// functions and the corresponding fragment ABI together, validate the
// vertex fetch interval and supply only verified read-only bindings.
struct IndexedBatchItem {
    id<MTLFunction> vertex, fragment;
    MTLVertexDescriptor* layout;
    NSDictionary* fragment_abi;
    Word target_mask, shader_mask, export_formats, blend_control;
    RasterState raster;
    bool front_clockwise, cull_back;
    std::span<const uint8_t> indices;
    Word index_width, instances, base_vertex;
    std::function<void(id<MTLRenderCommandEncoder>)> bind;
};

// Exactly one pass per ordered journal entry. The caller expands DCC
// before entry and retains responsibility for keys, aliases and publication.
std::vector<uint8_t> replay_indexed_batch(id<MTLCommandQueue>, const IndexedAttachment&,
    std::span<const uint8_t> initial, std::span<const IndexedBatchItem>);
}
