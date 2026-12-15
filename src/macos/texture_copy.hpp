#pragma once
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>

namespace ps5::macos {
// Validate on submission, before the stream reserves a slot. A BGRA blit
// never samples the source, so existing render-target-only textures work.
inline bool presentation_source(id<MTLDevice> device, id<MTLTexture> texture,
                                NSUInteger width, NSUInteger height) {
    if (!texture || texture.device != device || texture.textureType != MTLTextureType2D ||
        texture.width != width || texture.height != height || texture.framebufferOnly ||
        texture.storageMode == MTLStorageModeMemoryless) return false;
    if (texture.pixelFormat == MTLPixelFormatBGRA8Unorm) return true;
    return texture.pixelFormat == MTLPixelFormatRGBA8Unorm &&
           (texture.usage == MTLTextureUsageUnknown || (texture.usage & MTLTextureUsageShaderRead)) &&
           MPSSupportsMTLDevice(device);
}

// Confined to one stream's serial worker. The destination is the matching
// BGRA8Unorm drawable, never an intermediate CPU image or staging texture.
class TextureCopy {
    MPSImageConversion *conversion_{};

public:
    bool encode(id<MTLCommandBuffer> command, id<MTLTexture> source, id<MTLTexture> destination) {
        if (!command) return false;
        if (source.pixelFormat == MTLPixelFormatRGBA8Unorm) {
            if (!conversion_) {
                // Preserve RGB even at alpha zero. There is no color-space
                // conversion or multiplication by alpha on this path.
                auto alpha = MPSAlphaTypeNonPremultiplied;
                conversion_ = [[MPSImageConversion alloc] initWithDevice:source.device
                    srcAlpha:alpha destAlpha:alpha backgroundColor:nil conversionInfo:nil];
                if (!conversion_) return false;
            }
            [conversion_ encodeToCommandBuffer:command sourceTexture:source destinationTexture:destination];
            return true;
        }
        auto copy = [command blitCommandEncoder];
        if (!copy) return false;
        [copy copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(source.width, source.height, 1)
                    toTexture:destination destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [copy endEncoding];
        return true;
    }
};
}
