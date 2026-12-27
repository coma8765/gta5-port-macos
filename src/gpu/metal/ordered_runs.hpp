#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ps5::gpu::metal {
// nullopt explicitly clears to transparent black. A load requires one
// complete, tightly packed image, borrowed only during preparation.
using InitialColor8 = std::optional<std::span<const uint8_t>>;

// Synchronous runs borrow the verified draw list until retirement.
// A boundary completes GPU work but keeps the attachment private.
struct OrderedRuns {
    enum class Route { shared, specialized };
    const Route route;
    explicit OrderedRuns(Route route) : route(route) {}
    virtual ~OrderedRuns() = default;
    virtual void append(size_t count) = 0;
    virtual std::vector<uint8_t> finish() = 0;
};
}
