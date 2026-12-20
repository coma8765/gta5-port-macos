#pragma once

#include "gpu/tiled.hpp"
#include "runtime/bounded.hpp"
#include "macos/runtime_channel.hpp"

namespace ps5::macos {
inline services::Pad::Source runtime_pad(const std::shared_ptr<RuntimeChannel>& channel) {
    if (!channel) return {};
    return pad_source(std::shared_ptr<PadChannel>(channel, &channel->pad));
}

// Both workers install the same input source and submission boundary.
// Admission must already be available. Never suspend the runtime here.
inline void bind_runtime(runtime::Limits& limits, const std::shared_ptr<RuntimeChannel>& channel,
                         gpu::Origin expected) {
    limits.pad_input = runtime_pad(channel);
    limits.observe_submission = [channel, expected](const auto& capture, auto addresses) noexcept {
        try {
            if (capture.origin == expected && channel->publish(capture, addresses)) return;
        } catch (...) {
            // Keep host errors visible even when the runtime isolates observers.
        }
        channel->cancel();
    };
}

// Snapshot supplied by the VideoOut owner for this submission. The owner
// must advance generation on replacement or relaunch, even for reused VAs.
struct DisplayRegistration {
    uint64_t generation{};
    gpu::Word queue_id{}, sequence{}, handle{};
    gpu::Word width{}, height{}, row_bytes{};
    std::vector<gpu::Address> addresses;
};

struct DisplayWriter {
    gpu::FlipRequest flip;
    gpu::TiledSurface surface;
    size_t draw_offset;
    bool final_attachment;
};

inline gpu::FrameCommands display_commands(const gpu::SubmissionCapture& capture, gpu::FramePolicy policy) {
    std::vector<gpu::Snapshot> memory;
    memory.reserve(capture.resources.size());
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    return gpu::CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                               capture.commands.address, policy);
}

// Selection identifies a draw request only. Ordered replay still has to
// prove resource lifetimes, write ordering and completion.
inline DisplayWriter display_writer(const gpu::FrameCommands& frame, size_t end,
                                    std::optional<gpu::TiledSurface> selected = {}) {
    bool final = true;
    for (auto i = frame.events.rbegin(); i != frame.events.rend(); ++i) {
        auto cmd = std::get_if<gpu::CommandEvent>(&*i);
        if (!cmd) continue;
        if (cmd->kind != gpu::CommandKind::draw) break;
        const auto target = gpu::tiled_target(*cmd);
        if (!selected || target == *selected) return {frame.flip, target, cmd->offset, final};
        if (target.address == selected->address)
            throw gpu::Error{"runtime_video_extent", frame.flip.offset};
        if (target.address < selected->address + selected->size &&
            selected->address < target.address + target.size)
            throw gpu::Error{"runtime_flip_alias", cmd->offset};
        final = false;
    }
    if (selected) throw gpu::Error{"runtime_flip_target", frame.flip.offset};
    throw gpu::Error{"missing_final_draw", end};
}

inline DisplayWriter registered_display_writer(const gpu::SubmissionCapture& capture,
                                                const DisplayRegistration& registration,
                                                uint64_t current_generation) {
    const auto frame = display_commands(capture, gpu::FramePolicy::generic);
    const auto& flip = frame.flip;
    const auto& r = registration;
    if (!current_generation || r.generation != current_generation ||
        !r.queue_id || r.queue_id != capture.queue_id || !r.sequence || r.sequence != capture.sequence)
        throw gpu::Error{"runtime_stale_registration", flip.offset};
    if (flip.handle != r.handle || flip.buffer >= r.addresses.size() ||
        (frame.rendering_wait && (frame.rendering_wait->handle != r.handle ||
                                  frame.rendering_wait->index >= r.addresses.size())))
        throw gpu::Error{"runtime_flip_target", flip.offset};
    const auto expected = gpu::rgba_tiles(r.addresses[flip.buffer], r.width, r.height);
    if (r.row_bytes != expected.row_bytes())
        throw gpu::Error{"runtime_video_pitch", flip.offset};
    for (size_t i = 0; i < r.addresses.size(); ++i) {
        if (i == flip.buffer) continue;
        const auto other = gpu::rgba_tiles(r.addresses[i], r.width, r.height);
        if (other.address < expected.address + expected.size &&
            expected.address < other.address + other.size)
            throw gpu::Error{"runtime_flip_alias", flip.offset};
    }
    return display_writer(frame, capture.commands.words.size(), expected);
}

// The legacy channel has no registration metadata beyond two addresses.
inline gpu::TiledSurface final_draw_target(const gpu::SubmissionCapture& capture, gpu::FlipRequest& flip) {
    const auto frame = display_commands(capture, gpu::FramePolicy::profiled);
    const auto writer = display_writer(frame, capture.commands.words.size());
    flip = writer.flip;
    return writer.surface;
}
}
