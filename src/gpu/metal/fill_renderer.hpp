#pragma once
#include "cache_stats.hpp"
#include "gpu/fill_dispatch.hpp"

#ifdef __OBJC__
#import <Metal/Metal.h>
#endif

// An isolated, immutable plan for the dispatch sequence before the first
// draw. No guest memory, synchronization or presentation is executed.
class FillBatch {
    using Word = ps5::gpu::Word;
    using Value = std::array<Word, 4>;
    struct Step {
        std::array<Word, ps5::gpu::fill_words> code;
        Value payload;
        std::size_t slot;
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
public:
    explicit FillBatch(const ps5::gpu::SubmissionCapture&);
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
    static int encode(FillRenderer&, id<MTLCommandBuffer>, const FillBatch&,
                      std::vector<Destination>&);
};
#endif
