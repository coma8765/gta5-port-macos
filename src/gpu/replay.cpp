#include "gpu/capture.hpp"

#include <limits>

namespace ps5::gpu {
namespace {
void check_range(Address address, std::size_t bytes, const char* reason, std::size_t index) {
    if (!address || bytes - 1 > std::numeric_limits<Address>::max() - address)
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
    const auto code = std::span(draw.shader);
    const auto& frame = queue.submit({draw.commands, resources}, code.last(3), code.first(3));
    if (frame.texture_version != draw.texture_version) throw Error{"texture_version_mismatch", index};

    const auto fence = frame.draw.fence;
    constexpr SyncKind order[]{SyncKind::submit, SyncKind::complete, SyncKind::flip, SyncKind::discard};
    for (std::size_t i = 0; i < draw.sync.size(); ++i) {
        const auto offset = index * draw.sync.size() + i;
        const auto [kind, recorded] = draw.sync[i];
        if (kind != order[i] && !(i == 3 && kind == SyncKind::presented))
            throw Error{"invalid_sync_order", offset};
        if (recorded != fence) throw Error{"sync_fence_mismatch", offset};
    }
    queue.complete(fence);
    queue.flip(fence);
    queue.discard(fence); // A recorded presentation never credits the replay.
    return frame;
}
}

int replay(const Capture& capture, const ReplayDraw& render) {
    if (!capture.queue_id) throw Error{"invalid_capture_queue", 0};
    if (capture.draws.empty() || capture.draws.size() > max_capture_draws)
        throw Error{"invalid_capture_count", 0};

    FrameQueue queue;
    std::vector<Frame> frames;
    frames.reserve(capture.draws.size());
    for (std::size_t i = 0; i < capture.draws.size(); ++i)
        frames.push_back(prepare(queue, capture.draws[i], i));

    for (const auto& frame : frames)
        if (int rc = render(frame)) return rc;
    return 0;
}
}
