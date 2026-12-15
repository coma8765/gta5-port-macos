#pragma once
#include "presenter.hpp"
#include <atomic>
#include <cmath>
#include <optional>

namespace presentation {
// Main queue only, except for the worker cancellation check.
struct ViewportAttempt {
    std::atomic<bool> cancelled{};
    bool copied{};
    std::optional<double> time;

    Action status(Clock::time_point now, Clock::time_point deadline, bool closed) const {
        return poll(now, deadline, closed || cancelled.load(), !copied || !time,
                    time && std::isfinite(*time) && *time > 0);
    }
};
}
