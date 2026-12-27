#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ps5::gpu::metal {
// Synchronous runs borrow the verified draw list until retirement.
// A boundary completes GPU work but keeps the attachment private.
struct OrderedRuns {
    virtual ~OrderedRuns() = default;
    virtual void append(size_t count) = 0;
    virtual std::vector<uint8_t> finish() = 0;
};
}
