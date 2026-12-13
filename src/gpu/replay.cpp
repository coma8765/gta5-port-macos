#include "gpu/capture.hpp"
#include "gpu/alias.hpp"

#include <limits>

namespace ps5::gpu {
namespace {
void check_range(Address address, std::size_t bytes, const char* reason, std::size_t index) {
    if (bytes - 1 > std::numeric_limits<Address>::max() - address)
        throw Error{reason, index, address, bytes};
}

// Capture metadata offsets count draws. Sync offsets count events across the
// stream. Command and shader errors retain their original word offsets.
Frame prepare(FrameQueue& queue, const CapturedDraw& draw, std::size_t index) {
    if (!draw.submit_pc || !draw.flip_pc) throw Error{"missing_capture_pc", index};
    check_range(draw.commands_address, std::span(draw.commands).size_bytes(), "command_range", index);
    check_range(draw.shader_address, std::span(draw.shader).size_bytes(), "shader_range", index);
    check_range(draw.texture_address, draw.texture.size(), "texture_range", index);

    const Snapshot resources[]{{draw.texture_address, draw.texture}};
    check_alias(draw.commands_address, draw.commands, draw.shader_address, draw.shader, index);
    check_alias(draw.commands_address, draw.commands, draw.texture_address, draw.texture, index);
    check_alias(draw.shader_address, draw.shader, draw.texture_address, draw.texture, index);

    const auto code = std::span(draw.shader);
    const auto& frame = queue.submit({draw.commands, resources}, code.last(3), code.first(3));
    if (frame.texture_version != draw.texture_version) throw Error{"texture_version_mismatch", index};

    const auto fence = frame.draw.fence;
    constexpr SyncKind order[]{SyncKind::submit, SyncKind::complete, SyncKind::flip, SyncKind::discard};
    for (std::size_t i = 0; i < draw.sync.size(); ++i) {
        const auto offset = index * draw.sync.size() + i;
        const auto [kind, recorded] = draw.sync[i];
        if (kind != order[i] && !(i == 3 && kind == SyncKind::presented))
            throw Error{"invalid_sync_order", offset, 0, 0, "sync"};
        if (recorded != fence) throw Error{"sync_fence_mismatch", offset, 0, 0, "sync"};
    }
    queue.complete(fence);
    queue.flip(fence);
    queue.discard(fence); // A recorded presentation never credits the replay.
    return frame;
}
}

int replay(const Capture& capture, const ReplayDraw& render) {
    if (!capture.queue_id) throw Error{"invalid_capture_queue", 0, 0, 0, "metadata"};
    if (capture.draws.empty() || capture.draws.size() > max_capture_draws)
        throw Error{.reason = "invalid_capture_count", .offset = 0, .stage = "metadata",
                    .queue_id = capture.queue_id};

    FrameQueue queue;
    std::vector<Frame> frames;
    frames.reserve(capture.draws.size());
    for (std::size_t i = 0; i < capture.draws.size(); ++i) {
        const auto& draw = capture.draws[i];
        try {
            frames.push_back(prepare(queue, draw, i));
        } catch (Error& e) {
            if (!e.stage) e.stage = "metadata";
            e.draw_index = i;
            e.queue_id = capture.queue_id;
            e.submit_pc = draw.submit_pc;
            e.locate(draw.commands_address, draw.shader_address + 3 * sizeof(Word), draw.shader_address);
            throw;
        }
    }

    for (const auto& frame : frames)
        if (int rc = render(frame)) return rc;
    return 0;
}
}
