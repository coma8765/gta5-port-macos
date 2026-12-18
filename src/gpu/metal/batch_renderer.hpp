#pragma once
#include "cache_stats.hpp"
#include "fill_renderer.hpp"
#include "gpu/raster.hpp"
#include "gpu/shader/primitive.hpp"

#include <optional>

namespace ps5::gpu::metal { class Executor; }

// Each opaque, nonzero ID names one RGBA8Unorm texture for the entire
// batch. Initialize once from rows or a uniform full overwrite. The caller
// verifies the original allocation size and ownership before assigning IDs.
struct BatchImage {
    ps5::gpu::Address id;
    ps5::gpu::Word width, height, row_bytes;
    std::span<const uint8_t> bytes;
    ps5::gpu::Address fill = 0;
};

enum class BatchFragment {
    masked, modulated, interpolated, alpha_composite,
    horizontal_filter, vertical_filter, procedural, color
};

struct BatchDraw {
    ps5::gpu::Address source, target;
    std::span<const ps5::gpu::Word> vertex, fragment;
    // Exactly the active records after first_vertex selection, packed
    // as float4 XYUV followed by RGBA8. Metal vertex_id starts at zero.
    std::span<const uint8_t> vertices;
    ps5::gpu::RasterState raster;
    ps5::gpu::PrimitiveRoute route;
    std::array<float, 2> viewport;
    std::array<int32_t, 2> texture_dimensions;
    // Amplitude/frequency, procedural divisors or color X/Y scales, then phase.
    std::array<float, 3> modulation{};
    ps5::gpu::Word write_mask = 15; // guest CB_TARGET_MASK, MRT0 only
    // Absent only for legacy masked and modulation draws. Alpha reads
    // descriptors at s0, s8, s16 through source and these two extra IDs.
    std::optional<BatchFragment> profile{};
    std::array<ps5::gpu::Address, 2> extra_sources{};
    float filter_step{}; // spacing in texels along the selected axis
    std::array<float,4> color{}; // color profile only, s12 descriptor + 0x4e0
};

// One serial owner per renderer. Source spans are borrowed only during
// encoding. run() waits and publishes a tightly packed CPU copy.
class BatchRenderer {
    struct Resources;
    std::shared_ptr<Resources> resources;
public:
    BatchRenderer();
    BatchRenderer(const BatchRenderer&) = delete;
    BatchRenderer& operator=(const BatchRenderer&) = delete;
#ifdef __OBJC__
    using Completion = void (^)(uint64_t token, id<MTLTexture> texture, double gpu_seconds, NSError *error);
    explicit BatchRenderer(id<MTLDevice> device);
    // Tokens increase from 1 or greater per renderer. Only a zero return
    // schedules a callback on a Metal thread, even if this renderer dies.
    // GPU failure supplies nil texture and an error. Success supplies a
    // read-only RGBA8Unorm texture and GPU seconds (zero if unavailable).
    int submit(std::span<const BatchImage>, std::span<const BatchDraw>, ps5::gpu::Address final_target,
               const FillBatch*, uint64_t token, Completion);
    // After callback delivery AND the last texture consumer, retire on the
    // serial owner before reusing this renderer, including on GPU failure.
    bool retire(uint64_t token);
private:
    friend class ObservedBatch;
    friend class ps5::gpu::metal::Executor;
    // Discarding uncommitted commands creates neither a callback nor a lease.
    struct Pending {
        id<MTLCommandBuffer> commands = nil;
        id<MTLTexture> texture = nil;
    };
    int prepare(std::span<const BatchImage>, std::span<const BatchDraw>, ps5::gpu::Address,
                const FillBatch*, uint64_t token, Pending&);
    void commit(const Pending&, uint64_t token, Completion);
public:
#endif
    ~BatchRenderer();
    int run(std::span<const BatchImage> images, std::span<const BatchDraw> draws,
            ps5::gpu::Address final_target, std::vector<uint8_t>& out,
            const FillBatch* fills = nullptr);
    // Test/diagnostic path only: request a completed Metal boolean visibility
    // result for the encoded render passes. The normal run/submit paths do not
    // allocate or attach a visibility buffer.
    int run_visibility(std::span<const BatchImage>, std::span<const BatchDraw>,
                       ps5::gpu::Address final_target, std::vector<uint8_t>& out,
                       bool& visible, const FillBatch* fills = nullptr);
    unsigned translations() const;
    unsigned pipelines() const;
    unsigned allocations() const;
    uint64_t completion_us() const;
    ps5::gpu::metal::CacheStats stats() const;
};
