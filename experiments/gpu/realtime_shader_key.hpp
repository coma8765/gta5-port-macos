#pragma once

#include "gpu/submission.hpp"

#include <string>

namespace ps5::gpu {

// Identifies only shader inputs. Render-target state, vertex payloads and
// resource contents used by the translated shader remain live.
std::string realtime_shader_key(const SubmissionCapture&, const CommandEvent&,
                                std::span<const Snapshot>);

} // namespace ps5::gpu
