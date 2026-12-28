#pragma once

#include "../live/shared_buffer_registry.hpp"

namespace ps5::gpu {

// Only the verified single-level, identity-mapped RGBA8 layout. The
// submission owner excludes writes until the consuming command has joined.
inline id<MTLTexture> shared_linear(id<MTLDevice> device, ::ps5::live::SharedBufferRegistry& registry,
                                    const cpu::GpuLease& lease, uint32_t width, uint32_t height, uint32_t pitch) {
    constexpr auto format = MTLPixelFormatRGBA8Unorm;
    const auto alignment = [device minimumLinearTextureAlignmentForPixelFormat:format];
    if (!alignment || lease.offset % alignment || pitch % alignment ||
        !width || width > 16384 || !height || height > 16384 || pitch != width * 4 ||
        size_t(pitch) * height != lease.size) return nil;
    const auto view = registry.blit(lease);
    if (!view || view->buffer.device != device) return nil;
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    return [view->buffer newTextureWithDescriptor:desc offset:view->offset bytesPerRow:pitch];
}
}
