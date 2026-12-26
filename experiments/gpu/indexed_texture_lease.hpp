#pragma once

#import <Metal/Metal.h>
#include "indexed_presentation.hpp"

namespace ps5::gpu {
inline void retain_indexed_texture(IndexedPresentation& request, uint64_t target, id<MTLTexture> image) {
    if (!image || image.pixelFormat != MTLPixelFormatBGRA8Unorm ||
        image.textureType != MTLTextureType2D || image.storageMode != MTLStorageModeShared ||
        !(image.usage & MTLTextureUsageShaderRead) || image.width != request.width ||
        image.height != request.height || !image.device.hasUnifiedMemory)
        throw std::runtime_error("invalid_indexed_display_texture");
    request.retain(target, request.width, request.height,
        std::shared_ptr<const void>((__bridge_retained const void*)image,
                                    [](const void* p) { CFRelease(p); }));
}
}
