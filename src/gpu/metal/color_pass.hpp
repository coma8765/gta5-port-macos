#pragma once
#include "gpu/raster.hpp"
#include <array>
#include <span>
#include <vector>

#import <Metal/Metal.h>

namespace ps5::gpu::metal {
// The caller validates guest ranges and shader bindings before encoding.
// Both paths supply a rebased vertex stream. Index values are relative to
// that stream, never to a guest base address.
struct Geometry {
    std::span<const uint8_t> vertices;
    id<MTLBuffer> vertex_buffer = nil;
    id<MTLBuffer> index_buffer = nil;
};

// Borrow uniform bytes only until encode_color_pass returns. Metal copies
// them into the command buffer, which retains texture and sampler resources.
struct Uniform {
    const void* data{};
    size_t size{};
};
struct Bindings {
    Uniform vertex;
    std::array<Uniform, 3> fragments{};
    std::array<id<MTLTexture>, 3> images{};
    id<MTLSamplerState> sampler = nil;
};

inline id<MTLTexture> color_texture(id<MTLDevice> device, MTLPixelFormat format,
                                    NSUInteger width, NSUInteger height, MTLTextureUsage usage,
                                    bool mipmapped = false) {
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                    width:width height:height mipmapped:mipmapped];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = usage;
    return [device newTextureWithDescriptor:desc];
}

// Keep a distinct store/load boundary per draw. A later draw can sample a
// previous target, and normalized attachment rounding happens after each draw.
inline bool encode_color_pass(id<MTLCommandBuffer> commands, id<MTLTexture> target,
                              id<MTLRenderPipelineState> pipeline, MTLLoadAction load,
                              const RasterState& raster, const Geometry& geometry,
                              id<MTLBuffer> visibility, const Bindings& bindings) {
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    auto color = pass.colorAttachments[0];
    color.texture = target;
    color.loadAction = load;
    color.clearColor = MTLClearColorMake(0, 0, 0, 0);
    color.storeAction = MTLStoreActionStore;
    if (visibility) pass.visibilityResultBuffer = visibility;
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return false;
    if (visibility) [encoder setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
    [encoder setRenderPipelineState:pipeline];
    [encoder setViewport:MTLViewport{raster.x, raster.y, raster.width, raster.height, 0, 1}];
    [encoder setScissorRect:MTLScissorRect{raster.left, raster.top, raster.scissor_width, raster.scissor_height}];
    if (geometry.vertex_buffer) [encoder setVertexBuffer:geometry.vertex_buffer offset:0 atIndex:0];
    else [encoder setVertexBytes:geometry.vertices.data() length:geometry.vertices.size() atIndex:0];
    [encoder setVertexBytes:bindings.vertex.data length:bindings.vertex.size atIndex:1];
    for (size_t i = 0; i < bindings.fragments.size(); ++i) {
        const auto& value = bindings.fragments[i];
        if (value.size) [encoder setFragmentBytes:value.data length:value.size atIndex:i];
    }
    for (size_t i = 0; i < bindings.images.size(); ++i)
        if (bindings.images[i]) [encoder setFragmentTexture:bindings.images[i] atIndex:i];
    if (bindings.sampler) [encoder setFragmentSamplerState:bindings.sampler atIndex:0];
    const auto primitive = raster.topology == PrimitiveTopology::line_list
        ? MTLPrimitiveTypeLine : MTLPrimitiveTypeTriangle;
    if (geometry.index_buffer)
        [encoder drawIndexedPrimitives:primitive indexCount:raster.vertex_count
                             indexType:MTLIndexTypeUInt32 indexBuffer:geometry.index_buffer indexBufferOffset:0];
    else
        [encoder drawPrimitives:primitive vertexStart:0 vertexCount:raster.vertex_count];
    [encoder endEncoding];
    return true;
}

inline bool complete(id<MTLCommandBuffer> commands) {
    [commands commit];
    [commands waitUntilCompleted];
    return commands.status == MTLCommandBufferStatusCompleted;
}

inline std::vector<uint8_t> read_color8(id<MTLTexture> texture) {
    std::vector<uint8_t> pixels(texture.width * texture.height * 4);
    [texture getBytes:pixels.data() bytesPerRow:texture.width * 4
           fromRegion:MTLRegionMake2D(0, 0, texture.width, texture.height) mipmapLevel:0];
    return pixels;
}
}
