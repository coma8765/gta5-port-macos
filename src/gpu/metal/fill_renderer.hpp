#pragma once
#include "cache_stats.hpp"
#include "gpu/fill_dispatch.hpp"
#include "gpu/commands.hpp"

#ifdef __OBJC__
#import <Metal/Metal.h>
#endif

enum class FillScope { initial, all, ordered_frame };

namespace ps5::gpu::metal {
struct OrderedFrameReplay;
struct OrderedSubmissionReplay;
}

// The default probe stops at the first draw. Ordered consumers explicitly
// select all dispatches and supply intervening graphics and synchronization.
class FillBatch {
    using Word = ps5::gpu::Word;
    using Value = std::array<Word, 4>;
    struct Step {
        std::array<Word, ps5::gpu::fill_words> code;
        Value payload;
        Value expected;
        std::size_t slot, offset, prior_draws;
    };
    struct Output {
        ps5::gpu::BufferExtent extent;
        Value value;
    };
    std::vector<Step> steps;
    std::vector<Output> outputs;
    std::size_t total{};
    friend class FillRenderer;
    friend struct FillEncoder;
    friend struct ps5::gpu::metal::OrderedFrameReplay;
    friend struct ps5::gpu::metal::OrderedSubmissionReplay;
    FillBatch(const ps5::gpu::SubmissionCapture&, FillScope, ps5::gpu::FramePolicy,
              ps5::gpu::FrameCommands*, const ps5::gpu::FrameCommands* = nullptr,
              std::vector<ps5::gpu::OrderedEvent>* offscreen = nullptr);
public:
    struct StepInfo {
        ps5::gpu::BufferExtent extent;
        Value expected;
        std::size_t offset, prior_draws, slot;
    };
    explicit FillBatch(const ps5::gpu::SubmissionCapture&, FillScope = FillScope::initial,
                       ps5::gpu::FramePolicy = ps5::gpu::FramePolicy::profiled);
    StepInfo step(std::size_t index) const {
        const auto& s = steps.at(index);
        return {extent(s.slot), s.expected, s.offset, s.prior_draws, s.slot};
    }
    std::size_t dispatches() const { return steps.size(); }
    std::size_t destinations() const { return outputs.size(); }
    std::size_t bytes() const { return total; }
    ps5::gpu::BufferExtent extent(std::size_t index) const { return outputs.at(index).extent; }
    Value expected(std::size_t index) const { return outputs.at(index).value; }
};

class FillRenderer {
    struct Resources;
    std::unique_ptr<Resources> resources;
    friend struct FillEncoder;
public:
    FillRenderer();
    ~FillRenderer();
    int run(const FillBatch&);
    unsigned compilations() const;
    unsigned allocations() const;
    uint64_t completion_us() const;
    ps5::gpu::metal::CacheStats stats() const;
};

#ifdef __OBJC__
// Append to a caller-owned serial command buffer. The caller may consume
// the results in a later encoder, then must retire before session reuse.
struct FillEncoder {
    struct Destination {
        ps5::gpu::Address address;
        id<MTLBuffer> buffer;
    };
    // One preparation per command buffer. Append nonempty consecutive
    // groups in order. A group may never cross an intervening draw.
    FillEncoder() = default;
    FillEncoder(const FillEncoder&) = delete;
    FillEncoder& operator=(const FillEncoder&) = delete;
    int prepare(FillRenderer&, id<MTLCommandBuffer>, const FillBatch&);
    int prepare(FillRenderer&, id<MTLCommandBuffer>, const FillBatch&, bool recycle_outputs);
    // Keep the prepared destinations and next dispatch across a queue-ordered split.
    bool continue_on(id<MTLCommandBuffer> tail) {
        if (!commands || !next || commands.status < MTLCommandBufferStatusCommitted ||
            commands.status == MTLCommandBufferStatusError ||
            !tail || tail.commandQueue != commands.commandQueue ||
            tail.status != MTLCommandBufferStatusNotEnqueued) return false;
        commands = tail;
        return true;
    }
    int group(std::size_t first, std::size_t count);
    int group(std::size_t first, std::size_t count, bool concurrent_if_disjoint);
    const std::vector<Destination>& destinations() const { return buffers; }

    // Compatibility path for a prefix without intervening graphics.
    static int encode(FillRenderer&, id<MTLCommandBuffer>, const FillBatch&,
                      std::vector<Destination>&);
private:
    struct Dispatch {
        id<MTLComputePipelineState> pipeline;
        std::array<ps5::gpu::Word, 4> payload;
        std::size_t slot, prior_draws, groups;
    };
    id<MTLCommandBuffer> commands = nil;
    std::vector<Destination> buffers;
    std::vector<Dispatch> work;
    std::size_t next{};
};
#endif
