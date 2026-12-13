#pragma once
#include "gpu/submission.hpp"

namespace ps5::gpu {
// Decode only. Completion and presentation belong to the queue owner.
const Frame& submit_snapshot(FrameQueue&, const SubmissionCapture&);
}
