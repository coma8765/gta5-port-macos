#pragma once

#import <Metal/Metal.h>
#include "realtime_surface_write.hpp"

namespace ps5::gpu {

// Read the completed linear blit as raw uint4 blocks. No filtering, color
// conversion, or float round trip. One lane writes one guest block. Padding
// from the existing fill is guest-visible, including on the final tile row.
struct RealtimeTiledReadback {
    id<MTLComputePipelineState> pipeline;
    id<MTLBuffer> coordinates;

    [[nodiscard]] bool prepare(id<MTLDevice> device) {
        if (pipeline && coordinates) return true;
        static constexpr char source[] = R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void swizzle(device const uint4* pixels [[buffer(0)]],
                    device const uint4* padding [[buffer(1)]],
                    device uint4* output [[buffer(2)]],
                    constant ushort* coords [[buffer(3)]],
                    constant uint2& shape [[buffer(4)]],
                    uint i [[thread_position_in_grid]]) {
    uint tile = i >> 12;
    uint local = coords[i & 4095u];
    uint x = (tile % shape.x) * 32 + (local & 31u);
    uint y = (tile / shape.x) * 128 + (local >> 5);
    if (y < shape.y) output[i] = pixels[y * shape.x * 32 + x];
    else output[i] = padding[i];
}
)metal";
        NSError* error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source] options:nil error:&error];
        auto kernel = [library newFunctionWithName:@"swizzle"];
        if (!kernel) return false;
        auto candidate = [device newComputePipelineStateWithFunction:kernel error:&error];
        if (!candidate || candidate.maxTotalThreadsPerThreadgroup < 256) return false;
        const auto& offsets = realtime_detail::tile_offsets<4, 128>();
        std::array<uint16_t, 4096> inverse{};
        for (unsigned y = 0; y < 128; ++y)
            for (unsigned x = 0; x < 32; ++x)
                inverse[offsets[y][x] / 16] = y * 32 + x;
        auto table = [device newBufferWithBytes:inverse.data() length:sizeof(inverse)
                                       options:MTLResourceStorageModeShared];
        if (!table) return false;
        pipeline = candidate;
        coordinates = table;
        return true;
    }

    static void check_inputs(TiledSurface surface, id<MTLBuffer> pixels, size_t offset,
                             id<MTLBuffer> padding) {
        if (surface.pixel_bytes() != 4 || surface.width % 128 || offset % 16 ||
            surface != color_tiles(surface.address, surface.width, surface.height, surface.format) ||
            offset > pixels.length || size_t(surface.row_bytes()) * surface.height > pixels.length - offset ||
            padding.length != surface.size)
            throw Error{"realtime_swizzle_extent", 0};
    }

    // False leaves the command buffer untouched. The caller can still swizzle
    // the packed readback on CPU. Invalid inputs and encoding failures are fatal.
    [[nodiscard]] bool encode(id<MTLDevice> device, id<MTLCommandBuffer> commands, TiledSurface surface,
                              id<MTLBuffer> pixels, size_t offset, id<MTLBuffer> padding, id<MTLBuffer> output,
                              size_t output_offset = 0) {
        check_inputs(surface, pixels, offset, padding);
        if (output_offset % 16 || output_offset > output.length ||
            (output && surface.size > output.length - output_offset))
            throw Error{"realtime_swizzle_extent", 0};
        if (!output || !prepare(device)) return false;
        auto encoder = [commands computeCommandEncoder];
        if (!encoder) throw Error{"realtime_swizzle_encoder_failed", 0};
        const Word shape[] = {surface.width / 128, surface.height};
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:pixels offset:offset atIndex:0];
        [encoder setBuffer:padding offset:0 atIndex:1];
        [encoder setBuffer:output offset:output_offset atIndex:2];
        [encoder setBuffer:coordinates offset:0 atIndex:3];
        [encoder setBytes:shape length:sizeof(shape) atIndex:4];
        [encoder dispatchThreads:MTLSizeMake(surface.size / 16, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        [encoder endEncoding];
        return true;
    }
};
}
