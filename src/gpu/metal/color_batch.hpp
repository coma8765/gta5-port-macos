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
    id<MTLCommandBuffer> const commands;
    ColorBatch(id<MTLCommandQueue> queue, ColorStreams& storage)
        : streams(storage), commands([queue commandBuffer]) {}

    bool draw(id<MTLTexture> target, id<MTLRenderPipelineState> pipeline, MTLLoadAction load,
              const RasterState& raster, const Bindings& bindings, std::span<const uint8_t> vertices,
              std::span<const uint32_t> indices = {}, id<MTLBuffer> visibility = nil) {
        Geometry geometry{vertices};
        if (vertices.size() >= 4096) {
            geometry.vertex_buffer = streams.upload(commands.device, next++, vertices);
            if (!geometry.vertex_buffer) return false;
        }
        if (!indices.empty()) {
            if (indices.size() != raster.vertex_count) return false;
            geometry.index_buffer = streams.upload(commands.device, next++, indices);
            if (!geometry.index_buffer) return false;
        }
        return encode_color_pass(commands, target, pipeline, load, raster, geometry, visibility, bindings);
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

// Render validated layers with an independently checked base pass. Submit
// overlays only after the caller accepts that pass. Retained stream storage
// and the target are local to this invocation, even for a shared queue.
template<class Draw>
std::vector<uint8_t> render_color_layers(id<MTLCommandQueue> queue, MTLPixelFormat format,
                                        unsigned width, unsigned height, std::span<const Draw> draws,
                                        auto&& encode, auto&& check_base) {
    if (draws.empty()) throw std::runtime_error("missing_color_layer");
    auto target = color_texture(queue.device, format, width, height, MTLTextureUsageRenderTarget);
    if (!target) throw std::runtime_error("batch_texture");
    ColorStreams streams;
    auto submit = [&](std::span<const Draw> group, MTLLoadAction load) {
        @autoreleasepool {
            ColorBatch batch(queue, streams);
            if (!batch.commands) throw std::runtime_error("batch_commands");
            for (const auto& draw : group) @autoreleasepool {
                encode(batch, target, draw, load);
            }
            if (!complete(batch.commands)) throw std::runtime_error("batch_execution");
        }
    };
    submit(draws.first(1), MTLLoadActionClear);
    {
        auto pixels = read_color8(target);
        check_base(pixels);
        if (draws.size() == 1) return pixels;
    }
    draws = draws.subspan(1);
    while (!draws.empty()) {
        const auto count = std::min<size_t>(32, draws.size());
        submit(draws.first(count), MTLLoadActionLoad);
        draws = draws.subspan(count);
    }
    return read_color8(target);
}
}
