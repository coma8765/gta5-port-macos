#include "gpu/compiled_draw.hpp"

#include "gpu/shader/fragment_resource.hpp"

namespace ps5::gpu {
void validate_compiled_draw(const CompiledDraw& compiled, const SubmissionCapture& capture,
                            const CommandEvent& draw) {
    if (compiled.queue != capture.queue_id || compiled.sequence != capture.sequence)
        throw Error{"compiled_draw_capture_mismatch", 0, 0, 0, "artifact"};
    if (compiled.packet_word_offset != draw.offset || compiled.first_vertex != draw.first_vertex() ||
        compiled.vertex_count != draw.count)
        throw Error{"compiled_draw_packet_mismatch", draw.offset, 0, 0, "packet"};
    if (compiled.vertex.guest_entry != fragment_resource::bound_entry(capture, draw, true).binding.entry() ||
        compiled.fragment.guest_entry != fragment_resource::bound_entry(capture, draw, false).binding.entry())
        throw Error{"compiled_draw_shader_mismatch", draw.offset, 0, 0, "packet"};
}

BoundCompiledDraw bind_compiled_draw(const CompiledDraw& compiled, const SubmissionCapture& capture) {
    std::vector<Snapshot> snapshots;
    snapshots.reserve(capture.resources.size());
    for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
    const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
                                                      capture.commands.address, FramePolicy::generic);
    if (frame.reset_state == no_frame_reset_packet)
        throw Error{"ordered_frame_missing_reset_provenance", frame.flip.offset, 0, 0, "packet"};
    for (const auto& event : frame.events) {
        const auto* draw = std::get_if<CommandEvent>(&event);
        if (!draw || draw->kind != CommandKind::draw) continue;
        validate_compiled_draw(compiled, capture, *draw);
        return {*draw, frame.reset_state};
    }
    throw Error{"missing_first_draw", capture.commands.words.size(), 0, 0, "packet"};
}
}
