#include "gpu/capture.hpp"

#include <algorithm>
#include <limits>

namespace ps5::gpu {
namespace {
void check_range(Address address, std::size_t bytes, const char* reason, std::size_t index) {
    if (bytes - 1 > std::numeric_limits<Address>::max() - address)
        throw Error{reason, index, address, bytes};
}

// Compare the original guest bytes, independent of host word representation.
template<std::size_t N>
auto guest_bytes(const std::array<Word, N>& words) {
    std::array<uint8_t, N * sizeof(Word)> bytes;
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = uint8_t(words[i / 4] >> (8 * (i % 4)));
    return bytes;
}

void check_alias(Snapshot a, Snapshot b, std::size_t index) {
    if (a.address > b.address) std::swap(a, b);
    // Subtract starts so a range ending at UINT64_MAX needs no one-past address.
    const auto delta = b.address - a.address;
    if (delta >= a.data.size()) return;
    const auto tail = a.data.subspan(delta);
    const auto overlap = std::min(tail.size(), b.data.size());
    for (std::size_t i = 0; i < overlap; ++i)
        if (tail[i] != b.data[i])
            throw Error{"snapshot_conflict", index, b.address + i, 1};
}

// Capture metadata offsets count draws. Sync offsets count events across the
// stream. Command and shader errors retain their original word offsets.
Frame prepare(FrameQueue& queue, const CapturedDraw& draw, std::size_t index) {
    if (!draw.submit_pc || !draw.flip_pc) throw Error{"missing_capture_pc", index};
    check_range(draw.commands_address, std::span(draw.commands).size_bytes(), "command_range", index);
    check_range(draw.shader_address, std::span(draw.shader).size_bytes(), "shader_range", index);
    check_range(draw.texture_address, draw.texture.size(), "texture_range", index);

    const Snapshot resources[]{{draw.texture_address, draw.texture}};
    const auto commands = guest_bytes(draw.commands);
    const auto shader = guest_bytes(draw.shader);
    const Snapshot command_range{draw.commands_address, commands};
    const Snapshot shader_range{draw.shader_address, shader};
    check_alias(command_range, shader_range, index);
    check_alias(command_range, resources[0], index);
    check_alias(shader_range, resources[0], index);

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
