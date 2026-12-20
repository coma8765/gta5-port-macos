#pragma once
#include "gpu/primitive_views.hpp"
#include "gpu/shader/fragment_resource.hpp"

#include <string_view>

namespace ps5::gpu {
inline constexpr std::size_t max_audit_draws = 64;
inline constexpr std::size_t max_generic_audit_draws = 128;

struct DrawRange {
    Address address;
    std::size_t size;
    bool captured; // contained in one snapshot, without validating its values
};

// Each binding indexes DrawRequirements::ranges. Only the active shader
// determines whether an SH slot contains a scalar or image descriptor.
struct DrawInputs {
    std::size_t offset, selectors, viewport, dimensions;
    std::optional<std::size_t> parameters, phase, filter_step, color;
    bool missing_window_offset;
    struct VertexInput {
        Address descriptor;
        Word count;
        Word first;
    };
    std::optional<VertexInput> vertex;
};

struct DrawRequirements {
    std::vector<DrawRange> ranges;
    std::vector<DrawInputs> draws;
};

inline void validate_draw_fragment(const SubmissionCapture& capture, const CommandEvent& draw, Word inputs) {
    if (inputs != 1 && inputs != 2) throw Error{"unknown_profile", draw.offset};
    resolve_draw_fragment(capture, draw, inputs);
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
inline FrameCommands reduce_draw_frame(const SubmissionCapture& capture,
                                       FramePolicy policy = FramePolicy::generic) {
    std::vector<Snapshot> memory;
    memory.reserve(capture.resources.size());
    for (const auto& resource : capture.resources)
        memory.push_back({resource.address, resource.bytes});
    return CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                         capture.commands.address, policy);
}

template<class OnDispatch>
DrawRequirements collect_geometry(const SubmissionCapture& capture, OnDispatch on_dispatch,
                                   FramePolicy policy = FramePolicy::generic,
                                   bool reuse_shader_proof = false,
                                   std::optional<FrameCommands>* paused_frame = nullptr) {
    if (policy != FramePolicy::generic) throw Error{"invalid_geometry_policy", 0};
    fragment_resource::validate_capture(capture);
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    std::optional<FrameCommands> local_frame;
    auto& reduced = paused_frame ? *paused_frame : local_frame;
    if (!reduced)
        reduced = CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                                capture.commands.address, policy);
    const auto& frame = *reduced;
    DrawRequirements result;
    auto add = [&](Address address, std::size_t size) {
        for (std::size_t i = 0; i < result.ranges.size(); ++i)
            if (result.ranges[i].address == address && result.ranges[i].size == size) return i;
        bool captured = true;
        try { resource_range(address, size, memory); }
        catch (const Error& error) {
            if (std::string_view(error.reason) != "missing_range") throw;
            captured = false;
        }
        result.ranges.push_back({address, size, captured});
        return result.ranges.size() - 1;
    };
    std::vector<std::pair<Word, Word>> vertex_programs, fragment_programs;
    auto validate_program = [&](const CommandEvent& draw, bool vertex) {
        using namespace fragment_resource;
        const auto binding = reduced_draw_binding(capture, draw, vertex);
        auto& checked = vertex ? vertex_programs : fragment_programs;
        const auto key = std::pair{binding.lo, binding.hi};
        if (std::ranges::find(checked, key) != checked.end()) return;
        const auto entry = lookup(capture, binding, vertex);
        if (vertex) (void)extract_program(entry, Profile::primitive);
        checked.push_back(key);
    };
    for (const auto& event : frame.events) {
        const auto* cmd = std::get_if<CommandEvent>(&event);
        if (!cmd) continue;
        if (cmd->kind == CommandKind::dispatch) {
            on_dispatch(*cmd);
            continue;
        }
        if (cmd->kind != CommandKind::draw) continue;
        if (result.draws.size() == max_generic_audit_draws)
            throw Error{"draw_audit_limit", cmd->offset};
        // The primitive decoder proves the known layout before the generic
        // path interprets the V# descriptor pointer. Fragment profile/code
        // identification is intentionally deferred to scalar enrichment.
        if (reuse_shader_proof) {
            // A successful registration and primitive code check depends only
            // on the exact binding and this unchanged capture. Every draw
            // still checks its own packet boundary and input registers.
            validate_program(*cmd, true);
            validate_program(*cmd, false);
        } else {
            resolve_primitive_vertex(capture, *cmd);
            fragment_resource::bound_entry(capture, *cmd, false);
        }
        const PrimitiveViews views(*cmd, memory, FramePolicy::generic);
        DrawInputs draw{};
        draw.offset = cmd->offset;
        draw.selectors = add(views.selectors_address(), 8);
        draw.viewport = add(views.viewport_buffer().load_address<2>(0), 8);
        draw.dimensions = add(views.dimensions_buffer().load_address<2>(0), 8);
        draw.vertex = DrawInputs::VertexInput{views.vertex_descriptor_address(),
                                              cmd->count, cmd->first_vertex()};
        result.draws.push_back(draw);
    }
    if (result.draws.empty()) throw Error{"missing_draw", capture.commands.words.size()};
    return result;
}

inline DrawRequirements collect_geometry(const SubmissionCapture& capture,
                                         FramePolicy policy = FramePolicy::generic) {
    return collect_geometry(capture, [](const CommandEvent&) {}, policy);
}

template<class OnDispatch>
DrawRequirements collect(const SubmissionCapture& capture, OnDispatch on_dispatch,
                         FramePolicy policy = FramePolicy::profiled,
                         const FrameCommands* paused_frame = nullptr) {
    fragment_resource::validate_capture(capture);
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    std::optional<FrameCommands> local_frame;
    if (!paused_frame)
        local_frame = CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                                    capture.commands.address, policy);
    const auto& frame = paused_frame ? *paused_frame : *local_frame;
    DrawRequirements result;
    std::vector<std::pair<Word, Word>> checked_vertices;
    struct CheckedFragment {
        std::pair<Word, Word> binding;
        Word inputs;
        fragment_resource::Profile profile;
    };
    std::vector<CheckedFragment> checked_fragments;
    // At most six intervals per draw. Only exact matches can share an ID.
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
        const auto draw_limit = policy == FramePolicy::generic ? max_generic_audit_draws : max_audit_draws;
        if (result.draws.size() == draw_limit)
            throw Error{"draw_audit_limit", cmd->offset};
        // Establish the active, registered programs before interpreting SH
        // contents as pointers. The events and registrations share one PS5S.
        fragment_resource::Profile profile;
        if (paused_frame) {
            using namespace fragment_resource;
            const auto vertex = reduced_draw_binding(capture, *cmd, true);
            const auto vertex_key = std::pair{vertex.lo, vertex.hi};
            if (std::ranges::find(checked_vertices, vertex_key) == checked_vertices.end()) {
                (void)extract_program(lookup(capture, vertex, true), Profile::primitive);
                checked_vertices.push_back(vertex_key);
            }
            const Word inputs = cmd->require(0xa1b6);
            const auto fragment = reduced_draw_binding(capture, *cmd, false);
            const auto fragment_key = std::pair{fragment.lo, fragment.hi};
            const auto checked = std::ranges::find_if(checked_fragments, [&](const auto& entry) {
                return entry.binding == fragment_key && entry.inputs == inputs;
            });
            if (checked != checked_fragments.end()) {
                validate_draw_inputs(*cmd, inputs);
                profile = checked->profile;
            } else {
                profile = resolve_draw_fragment(capture, *cmd, inputs).profile;
                checked_fragments.push_back({fragment_key, inputs, profile});
            }
        } else {
            resolve_primitive_vertex(capture, *cmd);
            profile = resolve_draw_fragment(capture, *cmd, cmd->require(0xa1b6)).profile;
        }
        const PrimitiveViews views(*cmd, memory, policy);
        DrawInputs draw{};
        draw.offset = cmd->offset;
        draw.selectors = add(views.selectors_address(), 8);
        draw.viewport = add(views.viewport_buffer().load_address<2>(0), 8);
        draw.dimensions = add(views.dimensions_buffer().load_address<2>(0), 8);
        if (fragment_resource::uses_parameters(profile)) {
            draw.parameters = add(parameter_buffer(*cmd).load_address<2>(0), 8);
            draw.phase = add(phase_buffer(*cmd).load_address<1>(0x570), 4);
        }
        if (profile == fragment_resource::Profile::color)
            draw.color = add(phase_buffer(*cmd).load_address<4>(ColorProgram::color_offset),
                             4 * sizeof(Word));
        if (fragment_resource::is_filter(profile))
            draw.filter_step = add(phase_buffer(*cmd).load_address<1>(FilterProgram::step().byte_offset),
                                   sizeof(Word));
        draw.missing_window_offset = !(cmd->require(0xa094) & 0x80000000) && !cmd->get(0xa080);
        if (policy == FramePolicy::generic)
            draw.vertex = DrawInputs::VertexInput{views.vertex_descriptor_address(), cmd->count,
                                                  cmd->first_vertex()};
        result.draws.push_back(draw);
    }
    if (result.draws.empty()) throw Error{"missing_draw", capture.commands.words.size()};
    return result;
}
}

// Describe up to six indirect shader inputs per draw and the relative scissor
// dependency in OBSERVED.md. No guest access or implied permission to read
// memory. A producer must verify ownership, visibility and the observation
// boundary separately. A captured range describes the original snapshot,
// never a value produced by a dispatch. Do not reuse across submissions.
inline DrawRequirements draw_requirements(const SubmissionCapture& capture,
                                          FramePolicy policy = FramePolicy::profiled) {
    return draw_detail::collect(capture, [](const CommandEvent&) {}, policy);
}
}
