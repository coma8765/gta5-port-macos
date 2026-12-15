#pragma once
#include "gpu/primitive_views.hpp"
#include "gpu/shader/fragment_resource.hpp"

#include <string_view>

namespace ps5::gpu {
inline constexpr std::size_t max_audit_draws = 64;

struct DrawRange {
    Address address;
    std::size_t size;
    bool captured; // contained in one snapshot, without validating its values
};

// Each binding indexes DrawRequirements::ranges. A masked draw consumes
// neither modulation input, even if SH retains an earlier descriptor.
struct DrawInputs {
    std::size_t offset, selectors, viewport, dimensions;
    std::optional<std::size_t> parameters, phase;
    bool missing_window_offset;
};

struct DrawRequirements {
    std::vector<DrawRange> ranges;
    std::vector<DrawInputs> draws;
};

inline void validate_draw_inputs(const CommandEvent& draw, Word inputs) {
    if (!(inputs == 1 && draw.require(0xa191) == 1) &&
        !(inputs == 2 && !draw.require(0xa191) && draw.require(0xa192) == 1))
        throw Error{"unsupported_input_control", draw.offset};
}

inline void validate_draw_fragment(const SubmissionCapture& capture, const CommandEvent& draw, Word inputs) {
    if (inputs == 1) {
        auto program = decode_modulation(resolve_bound_modulation(capture, draw).words);
        if (program.resource_sgpr() || program.sampler_sgpr() != 8 || program.m0_sgpr() != 20 ||
            program.parameters().resource_sgpr != 16 || program.parameters().byte_offset != 0 ||
            program.phase().resource_sgpr != 12 || program.phase().byte_offset != 0x570)
            throw Error{"unsupported_modulation_binding", draw.offset};
    } else if (inputs == 2) {
        auto program = decode_masked(resolve_bound_masked(capture, draw).words);
        auto& p = program.products();
        if (p.resource_sgpr() || p.sampler_sgpr() != 8 || p.m0_sgpr() != 12)
            throw Error{"unsupported_mask_binding", draw.offset};
    } else throw Error{"unknown_profile", draw.offset};
}

inline Float4Buffer modulation_buffer(const CommandEvent& draw, Word first, Word records) {
    std::array<Word, 4> words;
    for (Word i = 0; i < words.size(); ++i) words[i] = draw.require(first+i);
    return Float4Buffer(words, records);
}

inline Float4Buffer parameter_buffer(const CommandEvent& draw) {
    return modulation_buffer(draw, 0x2c1c, 1);
}

inline Float4Buffer phase_buffer(const CommandEvent& draw) {
    return modulation_buffer(draw, 0x2c18, 91);
}

namespace draw_detail {
template<class OnDispatch>
DrawRequirements collect(const SubmissionCapture& capture, OnDispatch on_dispatch) {
    fragment_resource::validate_capture(capture);
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                                      capture.commands.address);
    DrawRequirements result;
    // At most five intervals per draw. Only exact matches can share an ID.
    auto add = [&](Address address, std::size_t size) {
        for (std::size_t i = 0; i < result.ranges.size(); ++i) {
            const auto& range = result.ranges[i];
            if (range.address == address && range.size == size) return i;
        }
        bool captured = true;
        try {
            resource_range(address, size, memory);
        } catch (const Error& e) {
            if (std::string_view(e.reason) != "missing_range") throw;
            captured = false;
        }
        result.ranges.push_back({address, size, captured});
        return result.ranges.size() - 1;
    };
    for (const auto& event : frame.events) {
        const auto* cmd = std::get_if<CommandEvent>(&event);
        if (!cmd) continue;
        if (cmd->kind == CommandKind::dispatch) {
            // A diagnostic needs the draw bindings on both sides of a
            // dispatch. Only the staging caller interprets its writes.
            on_dispatch(*cmd);
            continue;
        }
        if (result.draws.size() == max_audit_draws)
            throw Error{"draw_audit_limit", cmd->offset};
        // Establish the active, registered programs before interpreting SH
        // contents as pointers. The events and registrations share one PS5S.
        resolve_primitive_vertex(capture, *cmd);
        const Word inputs = cmd->require(0xa1b6);
        validate_draw_inputs(*cmd, inputs);
        validate_draw_fragment(capture, *cmd, inputs);
        const PrimitiveViews views(*cmd, memory);
        DrawInputs draw{};
        draw.offset = cmd->offset;
        draw.selectors = add(views.selectors_address(), 8);
        draw.viewport = add(views.viewport_buffer().load_address<2>(0), 8);
        draw.dimensions = add(views.dimensions_buffer().load_address<2>(0), 8);
        if (inputs == 1) {
            draw.parameters = add(parameter_buffer(*cmd).load_address<2>(0), 8);
            draw.phase = add(phase_buffer(*cmd).load_address<1>(0x570), 4);
        }
        draw.missing_window_offset = !(cmd->require(0xa094) & 0x80000000) && !cmd->get(0xa080);
        result.draws.push_back(draw);
    }
    if (result.draws.empty()) throw Error{"missing_draw", capture.commands.words.size()};
    return result;
}
}

// Describe only the five indirect shader inputs and relative scissor
// dependency in OBSERVED.md. No guest access or implied permission to read
// memory. A producer must verify ownership, visibility and the observation
// boundary separately. A captured range describes the original snapshot,
// never a value produced by a dispatch. Do not reuse across submissions.
inline DrawRequirements draw_requirements(const SubmissionCapture& capture) {
    return draw_detail::collect(capture, [](const CommandEvent&) {});
}
}
