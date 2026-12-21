#pragma once
#include "gpu/submission.hpp"

namespace ps5::gpu {
// Validate the same shader, bindings and backing as execution without
// creating a Metal device, dispatching work or publishing a write.
void inspect_clear(const SubmissionCapture&, const CommandEvent& dispatch);

// Standalone compute probe. The offset is relative to the original command
// buffer. No queue retirement, timestamp publication or display is implied.
Resource offline_clear(const SubmissionCapture&, const CommandEvent& dispatch);
}
