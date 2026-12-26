#pragma once
#include "gpu/depth_pass.hpp"

#include <algorithm>
#include <map>

namespace ps5::gpu {
// Classify one complete graphics IB. The caller proves the branch is taken,
// that no context is already pushed and that no pixel program is inherited.
// Its queue must retain SH, UC and NUM_INSTANCES after the CX pop.
//
// AnyPS5 7251c7a8 Pm4.cpp ApplyContextState and QueueState.hpp save and
// reset only context registers. Use a local bank here so the caller's CX
// cannot change, even on rejection. All decisions require explicit writes.
inline std::vector<Resource> offline_depth(const SubmissionCapture& capture,
                                           std::span<const Word> child_words,
                                           bool no_pixel_shader) {
    if (!no_pixel_shader) throw Error{"unproven_depth_shader_state", 0, 0, 0, "packet"};
    std::vector<Snapshot> snapshots;
    for (const auto& r : capture.resources) snapshots.push_back({r.address, r.bytes});
    (void)depth_pass_packets({child_words, snapshots});
    return {};
}
}
