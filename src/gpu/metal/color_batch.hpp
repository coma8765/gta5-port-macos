#pragma once
#include "color_pass.hpp"
#include "cache_stats.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace ps5::gpu::metal {
// Allocate the queue on first use so validation can run without a GPU.
// A caller-supplied device must also own all pipeline and sampler state.
struct ColorQueue {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;

    void prepare_queue() {
        if (!device) device = MTLCreateSystemDefaultDevice();
        if (device && !queue) queue = [device newCommandQueue];
    }
};

// One encoding owner. Reuse storage only after the previous
// command buffer completed or was discarded. BatchRenderer's lease enforces
// this for asynchronous submissions. Synchronous layers wait between groups.
class ColorStreams {
    friend class ColorBatch;
    std::vector<id<MTLBuffer>> streams;
    uint64_t allocations{}, hits{};

    id<MTLBuffer> upload(id<MTLDevice> device, size_t next, auto data) {
        if (next == streams.size()) streams.push_back(nil);
        auto& slot = streams[next];
        if (!slot || slot.length < data.size_bytes()) {
            slot = [device newBufferWithLength:data.size_bytes()
                                            options:MTLResourceStorageModeShared];
            if (!slot) return nil;
            ++allocations;
        } else ++hits;
        std::memcpy(slot.contents, data.data(), data.size_bytes());
        return slot;
    }

public:
    CacheStats stats() const {
        CacheStats result;
        result.buffers = allocations;
        result.buffer_hits = hits;
        for (auto buffer : streams) result.retained_bytes += buffer.allocatedSize;
        return result;
    }
};

class ColorBatch {
    ColorStreams& streams;
    size_t next{};
public:
    explicit ColorBatch(ColorStreams& storage) : streams(storage) {}

    bool upload(id<MTLDevice> device, Geometry& geometry, std::span<const uint32_t> indices) {
        const auto vertices = geometry.vertices;
        if (vertices.size() >= 4096) {
            geometry.vertex_buffer = streams.upload(device, next++, vertices);
            if (!geometry.vertex_buffer) return false;
        }
        if (!indices.empty()) {
            geometry.index_buffer = streams.upload(device, next++, indices);
            if (!geometry.index_buffer) return false;
        }
        return true;
    }
};

// The source is either caller-owned rows or a single detiled mip. Metal
// copies the data immediately, so a level can be discarded after upload.
inline bool upload_color8(id<MTLTexture> image, unsigned level, std::span<const uint8_t> bytes,
                          size_t row_bytes) {
    if (!image || level >= image.mipmapLevelCount) return false;
    const auto w = std::max<NSUInteger>(1, image.width >> level);
    const auto h = std::max<NSUInteger>(1, image.height >> level);
    if (row_bytes < w * 4 || h > bytes.size() / row_bytes) return false;
    [image replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:level
               withBytes:bytes.data() bytesPerRow:row_bytes];
    return true;
}

// Borrow one tightly packed image or decode one mip at a time. The adapter
// supplies the source layout, leaving all Metal resource creation here.
inline id<MTLTexture> sampled_color8(id<MTLDevice> device, MTLPixelFormat format,
                                     unsigned width, unsigned height, bool mipmapped,
                                     std::span<const uint8_t> source, auto decode_level) {
    auto image = color_texture(device, format, width, height, MTLTextureUsageShaderRead, mipmapped);
    if (!image) return nil;
    if (!mipmapped) return upload_color8(image, 0, source, 4 * width) ? image : nil;
    for (unsigned level = 0; level < image.mipmapLevelCount; ++level) {
        auto bytes = decode_level(source, level);
        if (!upload_color8(image, level, bytes, 4 * std::max(1u, width >> level))) return nil;
    }
    return image;
}
}
