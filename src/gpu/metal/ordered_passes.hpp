#pragma once
#include "color_batch.hpp"

namespace ps5::gpu::metal {
// Providers retain validated resources and lend uniforms only until draw
// returns. Both geometry forms use rebased, tightly packed streams.
struct ColorDraw {
    id<MTLTexture> target;
    id<MTLRenderPipelineState> pipeline;
    MTLLoadAction load;
    const RasterState& raster;
    const Bindings& bindings;
    std::span<const uint8_t> vertices;
    std::span<const uint32_t> indices{};
    id<MTLBuffer> visibility = nil;
};

// Fill groups are coalesced by the resource planner. Never reorder them
// across draws or drop a trailing fill.
class OrderedPasses {
    ColorBatch batch;
    MTLRenderPassDescriptor* descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLRenderCommandEncoder> encoder = nil;

public:
    id<MTLCommandBuffer> commands;
    OrderedPasses(id<MTLCommandBuffer> buffer, ColorStreams& streams)
        : batch(streams), commands(buffer) {}
    OrderedPasses(const OrderedPasses&) = delete;
    ~OrderedPasses() { close(); }

    void close() {
        [encoder endEncoding];
        encoder = nil;
    }

    // Only draws with proven non-aliasing inputs may continue an encoder.
    // Rebased streams require a store/load rounding boundary.
    id<MTLRenderCommandEncoder> begin(id<MTLTexture> target, bool allow_continue,
                                      std::optional<MTLClearColor> clear = {},
                                      id<MTLBuffer> visibility = nil) {
        auto color = descriptor.colorAttachments[0];
        if (encoder && allow_continue && !clear && !visibility &&
            !descriptor.visibilityResultBuffer && color.texture == target)
            return encoder;
        close();
        color.texture = target;
        color.loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
        color.clearColor = clear.value_or(MTLClearColorMake(0, 0, 0, 0));
        color.storeAction = MTLStoreActionStore;
        descriptor.visibilityResultBuffer = visibility;
        encoder = [commands renderCommandEncoderWithDescriptor:descriptor];
        return encoder;
    }

    bool draw(const ColorDraw& d) {
        if (!d.target || !d.pipeline || d.vertices.empty() || !d.raster.vertex_count ||
            !d.bindings.vertex.data || !d.bindings.vertex.size ||
            (d.load != MTLLoadActionLoad && d.load != MTLLoadActionClear) ||
            (!d.indices.empty() && d.indices.size() != d.raster.vertex_count)) return false;
        for (auto image : d.bindings.images)
            if (image == d.target) return false;
        for (const auto& uniform : d.bindings.fragments)
            if (uniform.size && !uniform.data) return false;
        Geometry geometry{d.vertices};
        if (!batch.upload(commands.device, geometry, d.indices)) return false;
        std::optional<MTLClearColor> clear;
        if (d.load == MTLLoadActionClear) clear = MTLClearColorMake(0, 0, 0, 0);
        if (!begin(d.target, false, clear, d.visibility)) return false;
        encode_color_pass(encoder, d.pipeline, d.raster, geometry, d.visibility, d.bindings);
        close();
        return true;
    }

    int execute(size_t count, const auto& groups, auto&& fill, auto&& render) {
        auto group = groups.begin();
        int rc = 0;
        for (size_t i = 0; i <= count; ++i) {
            if (group != groups.end() && group->prior_draws == i) {
                close();
                rc = fill(*group++, i);
                if (rc) break;
            }
            if (i == count) break;
            rc = render(i);
            if (rc) break;
        }
        close();
        if (!rc && group != groups.end()) throw std::logic_error("invalid_fill_order");
        return rc;
    }

    int execute(size_t count, auto&& render) {
        struct Boundary { size_t prior_draws; };
        return execute(count, std::span<const Boundary>{}, [](auto&, size_t) { return 0; }, render);
    }
};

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
            OrderedPasses batch([queue commandBuffer], streams);
            if (!batch.commands) throw std::runtime_error("batch_commands");
            batch.execute(group.size(), [&](size_t i) {
                @autoreleasepool {
                    encode(batch, target, group[i], load);
                    return 0;
                }
            });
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
