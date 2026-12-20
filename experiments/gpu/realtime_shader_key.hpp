#pragma once

#include "gpu/submission.hpp"

#include <memory>
#include <string>

namespace ps5::gpu {

// Identifies only shader inputs. Render-target state, vertex payloads and
// resource contents used by the translated shader remain live.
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
    std::string key(const CommandEvent&);
};

} // namespace ps5::gpu
