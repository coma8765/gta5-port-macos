#pragma once
#include "scoped_indexed_import.hpp"
#include "scoped_indexed_bindings.hpp"
#include "scoped_indexed_raster.hpp"
#include "scoped_indexed_raster_queue.hpp"
#include "../gpu/indexed_bindings.hpp"
#include "../gpu/indexed_pair_metal.hpp"

namespace ps5::runtime::live_profile {
// AnyPS5 TextureFormat.cpp maps format 50 with canonical selectors to
// A2B10G10R10_UNORM_PACK32. Populate complete slices without a CPU mirror
// of the array. The caller must authenticate the descriptor and the ABI
// before binding this texture to a compiled fragment stage.
inline id<MTLTexture> indexed_array_texture(id<MTLDevice> device, const IndexedArrayUse& use,
                                            auto&& stream) {
    const auto info=gpu::indexed_standard_input(use.descriptor,use.draw);
    if (!device.hasUnifiedMemory || use.descriptor[3]!=0xd0900fac ||
        info.plane.bytes>IndexedArrayInputs::storage_limit)
        throw gpu::Error{"unsupported_indexed_array_texture",use.draw};
    auto desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Unorm
                       width:info.width height:info.height mipmapped:NO];
    desc.textureType=MTLTextureType2DArray;
    desc.arrayLength=info.layers;
    desc.storageMode=MTLStorageModeShared;
    desc.usage=MTLTextureUsageShaderRead;
    auto texture=[device newTextureWithDescriptor:desc];
    if (!texture) throw gpu::Error{"indexed_array_allocation",use.draw};
    size_t next=0;
    const auto pitch=(info.width+127)/128;
    stream([&](gpu::Word layer,gpu::Word x,gpu::Word y,gpu::Word w,gpu::Word h,
               std::span<const uint8_t> data) {
        const size_t block=next%info.slice_bytes/65536;
        if (next>=info.plane.bytes || layer!=next/info.slice_bytes ||
            x!=128*(block%pitch) || y!=128*(block/pitch) ||
            w!=std::min(128u,info.width-x) || h!=std::min(128u,info.height-y) ||
            data.size()!=4*w*h) throw gpu::Error{"invalid_indexed_array_tile",use.draw};
        [texture replaceRegion:MTLRegionMake2D(x,y,w,h) mipmapLevel:0 slice:layer
                     withBytes:data.data() bytesPerRow:w*4 bytesPerImage:data.size()];
        next+=65536;
    });
    if (next!=info.plane.bytes) throw gpu::Error{"incomplete_indexed_array",use.draw};
    return texture;
}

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
