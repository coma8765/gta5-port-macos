#pragma once

#include "gpu/submission.hpp"

#include <memory>
#include <string>

namespace ps5::gpu {

// Reproduce the prepared v2 key from a validated capture, its snapshots
// and a draw reduced from that same capture. Both complete registered
// programs, active users, descriptors, shader context and range participate.
// Mutable payloads stay live. Compiler and host compatibility are separate
// admission checks and cannot be inferred from a matching draw key.
std::string realtime_shader_key(const SubmissionCapture&, const CommandEvent&,
                                std::span<const Snapshot>);

// Borrows one immutable capture. Repeated draws can reuse the checked
// shader program prefix, while all draw-specific key inputs are read anew.
class RealtimeShaderKeys {
    struct State;
    std::unique_ptr<State> state;

public:
    RealtimeShaderKeys(const SubmissionCapture&, std::span<const Snapshot>, bool prefilter = false);
    ~RealtimeShaderKeys();
    // The secondary identifier permits range changes and proven table
    // relocations while retaining the complete table bytes. It cannot
    // authorize a binding without an imported range proof.
    std::string key(const CommandEvent&, std::string* range_family = nullptr);
};

} // namespace ps5::gpu
