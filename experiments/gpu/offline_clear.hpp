#pragma once
#include "gpu/submission.hpp"

namespace ps5::gpu {
// Standalone compute probe. The offset is relative to the original command
// buffer. No queue retirement, timestamp publication or display is implied.
Resource offline_clear(const SubmissionCapture&, const CommandEvent& dispatch);
}
