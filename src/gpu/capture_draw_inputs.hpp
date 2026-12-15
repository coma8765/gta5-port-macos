#pragma once
#include "gpu/draw_requirements.hpp"

namespace ps5::gpu {
// Call synchronously while the submission and input allocations are frozen
// at the same observation boundary. The provider verifies ownership, read
// permission and visibility. It returns an owned Resource for exactly the
// requested interval, or std::nullopt if it cannot verify and copy it.
// Never satisfy requests from a later observation or synthesize CX state.
template<class Provider>
SubmissionCapture capture_draw_inputs(const SubmissionCapture& capture, Provider&& provider) {
    const auto plan = draw_requirements(capture);

    // Validate the entire proposed PS5S layout before the first callback.
    // Partial snapshots must not be combined, patched or read a second time.
    std::vector<BufferRange> layout;
    layout.reserve(capture.resources.size() + plan.ranges.size());
    for (const auto& r : capture.resources)
        layout.push_back({r.address, r.bytes.size()});
    for (std::size_t i = 0; i < plan.ranges.size(); ++i) {
        const auto& input = plan.ranges[i];
        // Exact aliases already share an ID. Reject differing overlapping
        // requests even when one existing snapshot contains both intervals.
        for (std::size_t j = 0; j < i; ++j) {
            const auto& prior = plan.ranges[j];
            if (prior.address < input.address + input.size && input.address < prior.address + prior.size)
                throw Error{"overlapping_draw_inputs", i, input.address, input.size, "resource"};
        }
        if (!input.captured) layout.push_back({input.address, input.size});
    }
    auto words = [](const WordBuffer& b) {
        return BufferRange{b.address, b.words.size() * sizeof(Word)};
    };
    validate_ranges(words(capture.commands), words(capture.vertex), words(capture.fragment), layout);

    auto staged = capture;
    staged.resources.reserve(layout.size());
    for (std::size_t i = 0; i < plan.ranges.size(); ++i) {
        const auto& input = plan.ranges[i];
        if (input.captured) continue;
        std::optional<Resource> r = provider(input.address, input.size);
        if (!r) throw Error{"missing_draw_input", i, input.address, input.size, "resource"};
        if (r->address != input.address || r->bytes.size() != input.size)
            throw Error{"wrong_draw_input", i, input.address, input.size, "resource"};
        // Retain only the four or eight active bytes, even if the provider
        // reserved a much larger backing allocation for its result.
        staged.resources.push_back(*r);
    }
    return staged;
}
}
