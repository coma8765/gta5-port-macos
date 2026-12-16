#pragma once
#include "gpu/draw_requirements.hpp"
#include "gpu/fill_dispatch.hpp"

namespace ps5::gpu {
namespace draw_detail {
inline void validate_fill_program(const SubmissionCapture& capture, const FillDispatch& dispatch,
                                  std::size_t offset) {
    // Register layout alone cannot establish a full overwrite. Resolve
    // the bound entry against the original snapshots before provider reads.
    const auto entry = dispatch.entry();
    const fragment_resource::Binding binding{Word(entry >> 8), Word(entry >> 40), offset};
    std::optional<fragment_resource::Allocation> allocation;
    for (const auto& r : capture.resources) {
        const auto match = fragment_resource::match(r, binding, fragment_resource::Stage::compute);
        if (!match) continue;
        if (allocation) throw Error{"ambiguous_fill_header", offset, entry};
        allocation = match;
    }
    if (!allocation) throw Error{"missing_fill_header", offset, entry};
    const auto [base, size] = *allocation;
    const auto code = std::ranges::find(capture.resources, base, &Resource::address);
    constexpr auto required = fill_words * sizeof(Word);
    if (code == capture.resources.end() || code->bytes.size() != size ||
        entry < base || size < required || entry - base > size - required)
        throw Error{"invalid_fill_code", offset, base, size, "resource"};
    const Snapshot program{base, code->bytes};
    dispatch.code(std::span{&program, 1});
}
}

// Call synchronously while the submission and input allocations are frozen
// at the same observation boundary. The provider verifies ownership, read
// permission and visibility. It returns an owned Resource for exactly the
// requested interval, or std::nullopt if it cannot verify and copy it.
// Never satisfy requests from a later observation or synthesize CX state.
template<class Provider>
SubmissionCapture capture_draw_inputs(const SubmissionCapture& capture, Provider&& provider) {
    // Decode destinations from the same reduced commands as the draws.
    // The diagnostic audit can still report dependencies independently
    // when the dispatch layout is unsupported for staging.
    struct Write {
        BufferExtent extent;
        std::size_t offset;
    };
    std::vector<Write> writes;
    const auto plan = draw_detail::collect(capture, [&](const CommandEvent& cmd) {
        if (writes.size() == max_fill_steps) throw Error{"fill_batch_limit", cmd.offset};
        const FillDispatch dispatch(cmd);
        draw_detail::validate_fill_program(capture, dispatch, cmd.offset);
        const auto dst = dispatch.destination();
        // Apply the same full-overwrite rule across draws as within a
        // prefix. Each dispatch counts toward the step limit, including
        // repeats of the same destination with different fill values.
        for (const auto& prior : writes) {
            const auto& other = prior.extent;
            if (dst.address == other.address && dst.size == other.size) continue;
            if (fill_overlaps(dst, other.address, other.size))
                throw Error{"partial_fill_alias", cmd.offset};
        }
        writes.push_back({dst, cmd.offset});
    });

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

    // Check both existing snapshots and proposed reads. Even a valid
    // provider cannot recover a post-dispatch value from the frozen input.
    for (const auto& [dst, offset] : writes) {
        check_fill_input(dst, capture.commands.address, capture.commands.words.size() * sizeof(Word), offset);
        for (const auto& range : layout)
            check_fill_input(dst, range.address, range.bytes, offset);
    }

    auto staged = capture;
    staged.resources.reserve(layout.size());
    for (std::size_t i = 0; i < plan.ranges.size(); ++i) {
        const auto& input = plan.ranges[i];
        if (input.captured) continue;
        std::optional<Resource> r = provider(input.address, input.size);
        if (!r) throw Error{"missing_draw_input", i, input.address, input.size, "resource"};
        if (r->address != input.address || r->bytes.size() != input.size)
            throw Error{"wrong_draw_input", i, input.address, input.size, "resource"};
        // Retain only the active bytes, even if the provider
        // reserved a much larger backing allocation for its result.
        staged.resources.push_back(*r);
    }
    return staged;
}
}
