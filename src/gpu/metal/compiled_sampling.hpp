#pragma once

#import <Metal/Metal.h>
#include "gpu/compiled_sampling.hpp"

namespace ps5::gpu::metal {

inline id<MTLSamplerState> compiled_sampler(id<MTLDevice> device, CompiledSampler mode) {
    auto desc = [MTLSamplerDescriptor new];
    const bool linear = mode == CompiledSampler::linear_repeat;
    desc.minFilter = desc.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    desc.sAddressMode = desc.tAddressMode = desc.rAddressMode =
        linear ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
    desc.normalizedCoordinates = YES;
    desc.mipFilter = MTLSamplerMipFilterNotMipmapped;
    return [device newSamplerStateWithDescriptor:desc];
}

inline id<MTLTexture> compiled_null_texture(id<MTLDevice> device) {
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                               width:1 height:1 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    auto texture = [device newTextureWithDescriptor:desc];
    constexpr uint32_t zero = 0;
    [texture replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 withBytes:&zero bytesPerRow:sizeof(zero)];
    return texture;
}
}
