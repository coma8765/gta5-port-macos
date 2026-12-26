#pragma once

#import <Metal/Metal.h>
#include "gpu/buffer_view.hpp"
#include "gpu/indexed_compute_image.hpp"

#include <cstring>
#include <stdexcept>

namespace ps5::gpu {
namespace compute_texture_detail {
struct Layout {
    MTLTextureType type;
    MTLPixelFormat format;
    MTLRegion region;
    size_t row, plane, bytes;
};

inline Layout layout(const IndexedComputeImage& image) {
    // The storage shader itself packs FP16 and 11:11:10 into integer
    // channels. Metal must not apply a second numeric conversion.
    if (image.keys.bytes && !image.volume && image.depth != 6)
        throw std::runtime_error("unsupported_indexed_compute_texture");
    const size_t bytes = indexed_storage_detail::linear_size(image);
    const size_t row = size_t(image.width) * image.texel_bytes;
    const size_t plane = row * image.height;
    // Both RG16 shaders write raw channel bits, including the packed half pair.
    if (!image.volume && image.layout != IndexedComputeImage::Layout::standard) {
        return {image.two_dimensional() ? MTLTextureType2D : MTLTextureType2DArray,
                image.layout == IndexedComputeImage::Layout::tiled_z16_array ? MTLPixelFormatR16Unorm :
                image.layout == IndexedComputeImage::Layout::standard_rgb11 ? MTLPixelFormatR32Uint :
                image.layout == IndexedComputeImage::Layout::standard_half4 ? MTLPixelFormatRGBA16Uint :
                image.layout == IndexedComputeImage::Layout::tiled_r16_mip ? MTLPixelFormatR16Uint :
                image.texel_bytes == 1 ? MTLPixelFormatR8Uint : MTLPixelFormatRG16Uint,
                MTLRegionMake2D(0,0,image.width,image.height),row,plane,bytes};
    }
    return {image.volume ? MTLTextureType3D : MTLTextureType2DArray,
            image.volume ? (image.keys.bytes ? MTLPixelFormatRGBA16Uint : MTLPixelFormatR16Uint) :
                image.keys.bytes ? MTLPixelFormatR32Uint :
                image.texel_bytes == 1 ? MTLPixelFormatR8Uint : MTLPixelFormatR32Float,
            MTLRegionMake3D(0,0,0,image.width,image.height,image.volume ? image.depth : 1u), row,plane,bytes};
}
}

inline id<MTLTexture> indexed_compute_texture(id<MTLDevice> device, const IndexedComputeImage& image) {
    if (!device || !device.hasUnifiedMemory) throw std::runtime_error("indexed_uma_required");
    const auto l = compute_texture_detail::layout(image);
    auto d = [MTLTextureDescriptor new];
    d.textureType = l.type;
    d.pixelFormat = l.format;
    d.width = image.width;
    d.height = image.height;
    d.depth = l.region.size.depth;
    d.arrayLength = image.volume ? 1 : image.depth;
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    auto texture = [device newTextureWithDescriptor:d];
    if (!texture) throw std::runtime_error("indexed_compute_texture_allocation");
    const auto linear = indexed_storage_linear(image);
    for (NSUInteger z=0; z<d.arrayLength; ++z)
        [texture replaceRegion:l.region mipmapLevel:0 slice:z withBytes:linear.data()+z*l.plane
                   bytesPerRow:l.row bytesPerImage:l.plane];
    return texture;
}

// The queue owner calls this only after successful command-buffer completion.
inline std::vector<uint8_t> indexed_texture_linear_result(id<MTLTexture> texture, const IndexedComputeImage& image) {
    const auto l = compute_texture_detail::layout(image);
    if (!texture || !texture.device.hasUnifiedMemory || texture.storageMode != MTLStorageModeShared ||
        texture.textureType != l.type || texture.pixelFormat != l.format ||
        texture.width != image.width || texture.height != image.height || texture.depth != l.region.size.depth ||
        texture.arrayLength != (image.volume ? 1 : image.depth) || texture.mipmapLevelCount != 1 ||
        !(texture.usage & MTLTextureUsageShaderWrite))
        throw std::runtime_error("invalid_indexed_compute_texture_result");
    std::vector<uint8_t> linear(l.bytes);
    for (NSUInteger z=0; z<texture.arrayLength; ++z)
        [texture getBytes:linear.data()+z*l.plane bytesPerRow:l.row bytesPerImage:l.plane
               fromRegion:l.region mipmapLevel:0 slice:z];
    return linear;
}

inline std::vector<Resource> indexed_texture_results(id<MTLTexture> texture, const IndexedComputeImage& image) {
    return indexed_storage_results(image,indexed_texture_linear_result(texture,image));
}

inline Resource indexed_texture_result(id<MTLTexture> texture, const IndexedComputeImage& image) {
    if (image.keys.bytes) throw std::runtime_error("missing_compute_key_output");
    auto writes = indexed_texture_results(texture,image);
    return std::move(writes.front());
}
}
