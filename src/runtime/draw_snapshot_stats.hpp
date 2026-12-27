#pragma once
#include "runtime/bounded.hpp"

#include <cinttypes>
#include <cstdio>

namespace ps5::runtime {
// Owner only. Compare the actual enqueued Result with the input, independently
// of the feature setting. Count owned payload bytes once, excluding metadata,
// vector capacity, raw submission and any guest or GPU transfers.
struct DrawSnapshotStats {
    uint64_t deferred{}, shared{}, bytes{}, shared_bytes{};

    void observe(const Result& input, const Result& copy) {
        ++deferred;
        if (!input.draw_inputs) return;
        const auto& data = *input.draw_inputs;
        uint64_t size{};
        for (const auto& b : data.sampled_backings) size += b.resource.bytes.size();
        for (const auto& b : data.initial_attachments) size += b.bytes.size();
        if (const auto& c = data.enriched) {
            for (const auto* buffer : {&c->commands, &c->vertex, &c->fragment})
                size += buffer->words.size() * sizeof(gpu::Word);
            for (const auto& r : c->resources) size += r.bytes.size();
        }
        bytes += size;
        if (copy.draw_inputs && &data == &*copy.draw_inputs) {
            ++shared;
            shared_bytes += size;
        }
    }

    void report() const {
        if (deferred)
            std::fprintf(stderr, "ARM_DRAW_SNAPSHOTS deferred=%" PRIu64 " shared=%" PRIu64
                         " bytes=%" PRIu64 " shared_bytes=%" PRIu64 "\n",
                         deferred, shared, bytes, shared_bytes);
    }
};
}
