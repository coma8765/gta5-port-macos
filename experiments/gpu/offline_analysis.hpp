#pragma once
#include "gpu/submission.hpp"
#include <iosfwd>

namespace ps5::gpu {
// Read-only inventory of a single submission. Never authorizes execution.
void analyze_all(const SubmissionCapture&, std::ostream&, size_t clock_samples = 0);
}
