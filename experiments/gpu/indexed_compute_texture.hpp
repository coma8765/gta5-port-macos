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
    // AnyPS5 TextureFormat.cpp: 11 R16_UINT, 5 R8_UINT, 22 R32_SFLOAT.
    // The image resolver has already verified the descriptor and its tiling.
    const auto limit = image.volume ? 2048u : 16384u;
    if (!image.width || image.width > limit || !image.height || image.height > limit ||
        !image.depth || image.depth > (image.volume ? 2048u : 1u) ||
        (image.volume ? image.texel_bytes != 2 : (image.texel_bytes != 1 && image.texel_bytes != 4)))
        throw std::runtime_error("unsupported_indexed_compute_texture");
    const size_t row = size_t(image.width) * image.texel_bytes;
    const size_t plane = row * image.height;
    const size_t bytes = plane * image.depth;
    check_resource_range(image.range.address,image.range.bytes);
    if (!image.range.address || image.range.bytes != image.bytes.size() ||
        image.range.bytes > (128u << 20) || bytes > image.range.bytes)
        throw std::runtime_error("invalid_indexed_compute_texture_extent");
    return {image.volume ? MTLTextureType3D : MTLTextureType2DArray,
            image.volume ? MTLPixelFormatR16Uint :
                (image.texel_bytes == 1 ? MTLPixelFormatR8Uint : MTLPixelFormatR32Float),
            MTLRegionMake3D(0,0,0,image.width,image.height,image.depth), row,plane,bytes};
}

// Metal exposes active texels in row order. Leave all other guest bytes alone.
template<class Copy>
inline void active_texels(const IndexedComputeImage& image, Copy copy) {
    size_t linear = 0;
    for (Word z = 0; z < image.depth; ++z)
        for (Word y = 0; y < image.height; ++y)
            for (Word x = 0; x < image.width; ++x) {
                const size_t offset = image.offset(x,y,z);
                if (offset > image.bytes.size() - image.texel_bytes)
                    throw std::runtime_error("invalid_indexed_compute_texture_offset");
                copy(linear,offset,image.texel_bytes);
                linear += image.texel_bytes;
            }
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
    d.depth = image.depth;
    d.arrayLength = 1;
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    auto texture = [device newTextureWithDescriptor:d];
    if (!texture) throw std::runtime_error("indexed_compute_texture_allocation");
    std::vector<uint8_t> linear(l.bytes);
    compute_texture_detail::active_texels(image,[&](size_t dst, size_t src, size_t n) {
        std::memcpy(linear.data()+dst,image.bytes.data()+src,n);
    });
    [texture replaceRegion:l.region mipmapLevel:0 slice:0 withBytes:linear.data()
               bytesPerRow:l.row bytesPerImage:l.plane];
    return texture;
}

// The queue owner calls this only after successful command-buffer completion.
inline Resource indexed_texture_result(id<MTLTexture> texture, const IndexedComputeImage& image) {
    const auto l = compute_texture_detail::layout(image);
    if (!texture || !texture.device.hasUnifiedMemory || texture.storageMode != MTLStorageModeShared ||
        texture.textureType != l.type || texture.pixelFormat != l.format ||
        texture.width != image.width || texture.height != image.height || texture.depth != image.depth ||
        texture.arrayLength != 1 || texture.mipmapLevelCount != 1 ||
        !(texture.usage & MTLTextureUsageShaderWrite))
        throw std::runtime_error("invalid_indexed_compute_texture_result");
    std::vector<uint8_t> linear(l.bytes);
    [texture getBytes:linear.data() bytesPerRow:l.row bytesPerImage:l.plane
           fromRegion:l.region mipmapLevel:0 slice:0];
    Resource result{image.range.address,{image.bytes.begin(),image.bytes.end()}};
    compute_texture_detail::active_texels(image,[&](size_t src, size_t dst, size_t n) {
        std::memcpy(result.bytes.data()+dst,linear.data()+src,n);
    });
    return result;
}
}
