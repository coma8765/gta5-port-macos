#pragma once
#include "gpu/submission.hpp"
#include <iosfwd>
#include <map>

namespace ps5::gpu {
// Read-only inventory. Never authorizes execution or stores guest values.
void analyze_all(const SubmissionCapture&, std::ostream&, size_t clock_samples = 0);

class OfflineAnalysis {
public:
    // One instance per stream. Index is the one-based journal position.
    // Only complete, retired submissions may establish label provenance.
    void submit(const SubmissionCapture&, std::ostream&, size_t clock_samples,
                size_t index, bool complete_and_retired);

private:
    size_t previous{};
    std::map<Address, size_t> labels;
};
}
