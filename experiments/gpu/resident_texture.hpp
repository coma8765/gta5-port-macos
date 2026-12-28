#pragma once

#include "gpu/resident_texture.hpp"
#include "gpu/metal/tiled_formats.hpp"
#include "realtime_surface_write.hpp"

namespace ps5::gpu {

// The caller retires the producer before handing off the texture and removes
// it from the writable pool. Consumers always receive a separate allocation.
class MetalResidentTexture final : public ResidentTexture {
    const id<MTLCommandQueue> commands;
    const id<MTLTexture> texture;
    const TiledSurface layout;

public:
    static bool eligible(id<MTLTexture> image, TiledSurface shape) {
        constexpr size_t limit = 8u * 1024 * 1024;
        if (!image || shape.size > limit || image.allocatedSize > limit ||
            image.textureType != MTLTextureType2D || image.mipmapLevelCount != 1 ||
            image.arrayLength != 1 || image.depth != 1 || image.sampleCount != 1 ||
            image.storageMode != MTLStorageModePrivate || image.framebufferOnly ||
            image.parentTexture || image.buffer || image.heap || image.iosurface || image.isSparse ||
            image.hazardTrackingMode == MTLHazardTrackingModeUntracked ||
            image.pixelFormat != metal::metal_tiled_format(shape.format) ||
            image.width != shape.width || image.height != shape.height ||
            shape.row_bytes() % 256 || size_t(shape.row_bytes()) * shape.height != shape.size)
            return false;
        if (@available(macOS 12.5, *)) {
            if (image.compressionType != MTLTextureCompressionTypeLossless) return false;
        }
        try {
            return shape == color_tiles(shape.address, shape.width, shape.height, shape.format);
        } catch (const Error&) {
            return false;
        }
    }

    MetalResidentTexture(id<MTLCommandQueue> source, id<MTLTexture> image, TiledSurface shape,
                         Word producer_queue, Word producer_sequence)
        : commands(source), texture(image), layout(shape) {
        if (!commands || commands.device != texture.device || !producer_sequence || !eligible(texture, shape))
            throw Error{"resident_texture_descriptor", 0, shape.address, shape.size, "renderer"};
        surface = shape;
        queue = producer_queue;
        sequence = producer_sequence;
    }

    void load(id<MTLBlitCommandEncoder> blit, id<MTLTexture> destination) const {
        if (surface != layout || blit.device != commands.device || destination.device != commands.device ||
            destination == texture || !eligible(destination, layout))
            throw Error{"resident_texture_consumer", 0, layout.address, layout.size, "renderer"};
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(layout.width, layout.height, 1)
                    toTexture:destination destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
    }

    void materialize(std::span<uint8_t> guest) const override {
        if (surface != layout || guest.size() != layout.size)
            throw Error{"resident_texture_extent", 0, layout.address, guest.size(), "renderer"};
        @autoreleasepool {
            auto packed = [commands.device newBufferWithLength:layout.size options:MTLResourceStorageModeShared];
            auto work = [commands commandBuffer];
            auto blit = [work blitCommandEncoder];
            if (!packed.contents || !blit)
                throw Error{"resident_readback_allocation", 0, layout.address, layout.size, "renderer"};
            [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(layout.width, layout.height, 1)
                         toBuffer:packed destinationOffset:0 destinationBytesPerRow:layout.row_bytes()
            destinationBytesPerImage:layout.size];
            [blit endEncoding];
            [work commit];
            [work waitUntilCompleted];
            if (work.status != MTLCommandBufferStatusCompleted)
                throw Error{"resident_readback_failed", 0, layout.address, layout.size, "renderer"};
            // Only complete tiles are admitted. No padding needs to be read
            // from guest memory or reconstructed from the original fill.
            const RealtimeSurfaceWrite write{layout, {static_cast<const uint8_t*>(packed.contents), layout.size},
                                             guest, {}};
            write_realtime_guest_surfaces({&write, 1});
        }
    }
};
}
