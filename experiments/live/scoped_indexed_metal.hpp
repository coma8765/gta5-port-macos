#pragma once
#include "scoped_indexed_import.hpp"
#include "scoped_indexed_bindings.hpp"
#include "scoped_indexed_raster.hpp"
#include "scoped_indexed_raster_queue.hpp"
#include "../gpu/indexed_bindings.hpp"
#include "../gpu/indexed_array_texture.hpp"
#include "../gpu/indexed_pair_metal.hpp"

namespace ps5::runtime::live_profile {
// One synchronous queue per ordered submission. Only the outer journal
// can publish guest writes. This adapter never acquires a display surface.
struct IndexedMetalFactory {
    static IndexedMetalProvider make(id<MTLCommandQueue> queue,
        std::filesystem::path root, std::vector<gpu::IndexedManifestHash> pins,
        IndexedRasterQueue raster) {
        if (!queue.device.hasUnifiedMemory || root.empty() || pins.empty()) return {};
        return IndexedMetalProvider(indexed_pack_provider(std::move(root),std::move(pins),
            [queue,raster=std::move(raster)](const IndexedPassRequest& r, const gpu::IndexedPair& pair) {
                @autoreleasepool {
                    const auto state = indexed_pass_raster(r.bindings,r.target,raster.inherited(r.capture));
                    const auto inputs = indexed_binding_inputs(r,pair.draw,IndexedBindingScope::independent);
                    const auto functions = gpu::indexed_pair_functions(queue.device,pair);
                    gpu::IndexedBatchItem item{functions.vertex,functions.fragment,nil,functions.fragment_abi,
                        state.target_mask,state.shader_mask,state.export_formats,state.blend,
                        state.raster,state.clockwise,state.cull_back};
                    return gpu::replay_bound_indexed_batch(queue,r.target,r.initial,std::move(item),
                                                           functions.vertex_abi,inputs);
                }
            }));
    }
};
}
