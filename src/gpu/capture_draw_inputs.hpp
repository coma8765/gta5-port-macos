#pragma once
#include "gpu/draw_requirements.hpp"
#include "gpu/fill_dispatch.hpp"

#include <utility>

namespace ps5::gpu {
namespace draw_detail {
struct FillWrite {
    BufferExtent extent;
    std::size_t offset;
};

inline std::array<Word, fill_words> validated_fill_code(const SubmissionCapture& capture,
                                                         Address entry, std::size_t offset) {
    // Register layout alone cannot establish a full overwrite. Resolve
    // the bound entry against the original snapshots before provider reads.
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
    std::array<Word, fill_words> words{};
    const auto start = entry - base;
    for (std::size_t i = 0; i < words.size() * sizeof(Word); ++i)
        words[i / sizeof(Word)] |= Word(code->bytes[start + i]) << (8 * (i % sizeof(Word)));
    try {
        decode_fill(words);
    } catch (Error& error) {
        error.word_address = entry + error.offset * sizeof(Word);
        throw;
    }
    return words;
}

inline void validate_fill_program(const SubmissionCapture& capture, const FillDispatch& dispatch,
                                  std::size_t offset) {
    (void)validated_fill_code(capture, dispatch.entry(), offset);
}

inline void validate_fill_program(const SubmissionCapture& capture, const FillFootprint& footprint,
                                  std::size_t offset) {
    (void)validated_fill_code(capture, footprint.program, offset);
}

template<class Provider, class ValidateWrite>
SubmissionCapture stage_draw_inputs(const SubmissionCapture& capture, const DrawRequirements& plan,
                                    std::span<const FillWrite> writes, Provider&& provider,
                                    ValidateWrite&& validate_write) {
    std::vector<BufferRange> layout;
    layout.reserve(capture.resources.size() + plan.ranges.size());
    for (const auto& r : capture.resources)
        layout.push_back({r.address, r.bytes.size()});
    for (std::size_t i = 0; i < plan.ranges.size(); ++i) {
        const auto& input = plan.ranges[i];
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
    for (const auto& [dst, offset] : writes) {
        check_fill_input(dst, capture.commands.address, capture.commands.words.size() * sizeof(Word), offset);
        for (const auto& range : layout)
            check_fill_input(dst, range.address, range.bytes, offset);
        validate_write(dst, offset);
    }

    auto staged = capture;
    staged.resources.reserve(layout.size());
    for (std::size_t i = 0; i < plan.ranges.size(); ++i) {
        const auto& input = plan.ranges[i];
        if (input.captured) continue;
        std::optional<Resource> resource = provider(input.address, input.size);
        if (!resource) throw Error{"missing_draw_input", i, input.address, input.size, "resource"};
        if (resource->address != input.address || resource->bytes.size() != input.size)
            throw Error{"wrong_draw_input", i, input.address, input.size, "resource"};
        staged.resources.push_back(std::move(*resource));
    }
    return staged;
}

template<class Provider>
SubmissionCapture stage_draw_inputs(const SubmissionCapture& capture, const DrawRequirements& plan,
                                    std::span<const FillWrite> writes, Provider&& provider) {
    return stage_draw_inputs(capture, plan, writes, std::forward<Provider>(provider),
                             [](const BufferExtent&, std::size_t) {});
}

inline DrawRequirements plan_geometry_capture(const SubmissionCapture& capture,
                                              std::vector<FillWrite>& writes,
                                              bool reuse_shader_proof,
                                              std::optional<FrameCommands>* paused_frame = nullptr,
                                              bool prefilter = false) {
    return collect_geometry(capture, [&](const CommandEvent& cmd) {
        if (writes.size() == max_fill_steps) throw Error{"fill_batch_limit", cmd.offset};
        const auto footprint = decode_fill_footprint(cmd);
        validate_fill_program(capture, footprint, cmd.offset);
        const auto dst = footprint.output;
        for (const auto& prior : writes) {
            if (dst.address == prior.extent.address && dst.size == prior.extent.size) continue;
            if (fill_overlaps(dst, prior.extent.address, prior.extent.size))
                throw Error{"partial_fill_alias", cmd.offset};
        }
        writes.push_back({dst, cmd.offset});
    }, FramePolicy::generic, reuse_shader_proof, paused_frame, prefilter);
}

inline std::vector<FillWrite> collect_geometry_fill_writes(const SubmissionCapture& capture,
                                                         bool reuse_shader_proof = false,
                                                         std::optional<FrameCommands>* paused_frame = nullptr,
                                                         bool prefilter = false) {
    std::vector<FillWrite> writes;
    (void)plan_geometry_capture(capture, writes, reuse_shader_proof, paused_frame, prefilter);
    return writes;
}
inline void append_fill_write(const SubmissionCapture& capture, const CommandEvent& cmd,
                              std::vector<FillWrite>& writes) {
    if (writes.size() == max_fill_steps) throw Error{"fill_batch_limit", cmd.offset};
    const FillDispatch dispatch(cmd);
    validate_fill_program(capture, dispatch, cmd.offset);
    const auto dst = dispatch.destination();
    // Repeated destinations still count toward the step limit.
    for (const auto& prior : writes) {
        const auto& other = prior.extent;
        if (dst.address == other.address && dst.size == other.size) continue;
        if (fill_overlaps(dst, other.address, other.size))
            throw Error{"partial_fill_alias", cmd.offset};
    }
    writes.push_back({dst, cmd.offset});
}

}

// Call synchronously while the submission and input allocations are frozen
// at the same observation boundary. The provider verifies ownership, read
// permission and visibility. It returns an owned Resource for exactly the
// requested interval, or std::nullopt if it cannot verify and copy it.
// Never satisfy requests from a later observation or synthesize CX state.
template<class Provider>
SubmissionCapture capture_draw_inputs(const SubmissionCapture& capture, Provider&& provider,
                                      FramePolicy policy = FramePolicy::profiled,
                                    const FrameCommands* paused_frame = nullptr) {
    std::vector<draw_detail::FillWrite> writes;
    const auto plan = draw_detail::collect(capture, [&](const CommandEvent& cmd) {
        draw_detail::append_fill_write(capture, cmd, writes);
    }, policy, paused_frame);

    return draw_detail::stage_draw_inputs(capture, plan, writes, std::forward<Provider>(provider));
}

template<class Provider, class ValidateWrite>
SubmissionCapture capture_geometry_inputs(const SubmissionCapture& capture, Provider&& provider,
                                          ValidateWrite&& validate_write) {
    const auto writes = draw_detail::collect_geometry_fill_writes(capture);
    const auto plan = draw_detail::collect_geometry(capture);
    return draw_detail::stage_draw_inputs(capture, plan, writes, std::forward<Provider>(provider),
                                          std::forward<ValidateWrite>(validate_write));
}

template<class Provider>
SubmissionCapture capture_geometry_inputs(const SubmissionCapture& capture, Provider&& provider) {
    return capture_geometry_inputs(capture, std::forward<Provider>(provider),
                                   [](const BufferExtent&, std::size_t) {});
}
}
