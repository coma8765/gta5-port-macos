#pragma once

#include "gpu/tiled.hpp"
#include "macos/runtime_channel.hpp"

namespace ps5::macos {
inline services::Pad::Source runtime_pad(const std::shared_ptr<RuntimeChannel>& channel) {
    if (!channel) return {};
    return pad_source(std::shared_ptr<PadChannel>(channel, &channel->pad));
}

// This identifies a requested surface only. The consumer must independently
// check its registration, render successfully and observe presentation.
inline gpu::TiledSurface final_draw_target(const gpu::SubmissionCapture& capture, gpu::FlipRequest& flip) {
    std::vector<gpu::Snapshot> memory;
    memory.reserve(capture.resources.size());
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    const auto frame = gpu::CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                                           capture.commands.address);
    for (auto i = frame.events.rbegin(); i != frame.events.rend(); ++i) {
        auto cmd = std::get_if<gpu::CommandEvent>(&*i);
        if (!cmd) continue;
        if (cmd->kind != gpu::CommandKind::draw) break;
        const auto target = gpu::tiled_target(*cmd);
        flip = frame.flip;
        return target;
    }
    throw gpu::Error{"missing_final_draw", capture.commands.words.size()};
}
}
