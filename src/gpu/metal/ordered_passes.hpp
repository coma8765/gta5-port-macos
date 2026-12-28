#pragma once
#include "color_batch.hpp"
#include "ordered_runs.hpp"

#include <memory>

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

// A single attachment can span multiple synchronous runs separated by
// compute or synchronization. Never resume a failed or retired submission.
using FirstColorCheck = void (*)(std::span<const uint8_t>);

class OrderedColorLayers {
    id<MTLCommandQueue> queue;
    id<MTLTexture> target;
    ColorStreams streams;
    MTLLoadAction initial;
    FirstColorCheck check_first;
    enum { empty, ready, closed } state = empty;

public:
    OrderedColorLayers(id<MTLCommandQueue> q, MTLPixelFormat format, unsigned width, unsigned height,
                       InitialColor8 image, FirstColorCheck check = nullptr)
        : queue(q), target(color_texture(q.device, format, width, height, MTLTextureUsageRenderTarget)),
          initial(image ? MTLLoadActionLoad : MTLLoadActionClear), check_first(check) {
        if (!target) throw std::runtime_error("batch_texture");
        if (image && (image->size() != size_t(width) * height * 4 ||
                      !upload_color8(target, 0, *image, size_t(width) * 4)))
            throw std::runtime_error("invalid_initial_color");
    }
    OrderedColorLayers(const OrderedColorLayers&) = delete;

    template<class Draw>
    void append(std::span<const Draw> draws, auto&& encode) {
        if (state == closed || draws.empty()) throw std::runtime_error("invalid_color_layers");
        const bool first = state == empty;
        state = closed;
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
        if (first) {
            submit(draws.first(1), initial);
            // Validate the completed first draw before another draw can
            // obscure holes. A failure leaves the layers permanently closed.
            if (check_first) check_first(read_color8(target));
            draws = draws.subspan(1);
        }
        while (!draws.empty()) {
            const auto count = std::min<size_t>(32, draws.size());
            submit(draws.first(count), MTLLoadActionLoad);
            draws = draws.subspan(count);
        }
        state = ready;
    }

    std::vector<uint8_t> finish() {
        if (state != ready) throw std::runtime_error("missing_color_layer");
        state = closed;
        return read_color8(target);
    }
};

// Keep the Metal objects and the cursor behind a C++ interface. Providers
// supply only validated bindings, an encoder and the initial attachment state.
template<class Draw, class Encode>
std::unique_ptr<OrderedRuns> prepare_color_runs(id<MTLCommandQueue> queue, MTLPixelFormat format,
        unsigned width, unsigned height, std::span<const Draw> draws, Encode encode, InitialColor8 image,
        FirstColorCheck check = nullptr) {
    struct Runs final : OrderedRuns {
        OrderedColorLayers layers;
        std::span<const Draw> remaining;
        Encode encode;

        Runs(id<MTLCommandQueue> q, MTLPixelFormat format, unsigned w, unsigned h,
             std::span<const Draw> draws, Encode encode, InitialColor8 image, FirstColorCheck check)
            : OrderedRuns(OrderedRuns::Route::shared), layers(q, format, w, h, image, check),
              remaining(draws), encode(encode) {}

        void append(size_t count) override {
            if (!count || count > remaining.size()) throw std::runtime_error("invalid_color_run");
            @autoreleasepool {
                @try {
                    layers.append(remaining.first(count), encode);
                    remaining = remaining.subspan(count);
                } @catch (NSException*) {
                    throw std::runtime_error("ordered_metal_exception");
                }
            }
        }

        std::vector<uint8_t> finish() override {
            if (!remaining.empty()) throw std::runtime_error("incomplete_color_runs");
            @autoreleasepool {
                @try {
                    return layers.finish();
                } @catch (NSException*) {
                    throw std::runtime_error("ordered_metal_exception");
                }
            }
        }
    };
    return std::make_unique<Runs>(queue, format, width, height, draws, encode, image, check);
}
}
