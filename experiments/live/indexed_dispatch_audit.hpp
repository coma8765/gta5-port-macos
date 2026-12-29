#pragma once
#include "gpu/metal/ordered_runs.hpp"

#include <stdexcept>

namespace ps5::runtime::live_profile {
// Probe state belongs to this execution only. Provider calls and checked CPU
// continuations do not select a graphics renderer.
struct IndexedDispatchAudit {
    uint64_t shared_flips{}, specialized_attempts{}, feedback_dispatches{}, shared_feedback_draws{};
    // Retain the probe field for compatibility. No CPU provider is installed.
    uint64_t cpu_feedback_draws{};
    // Count only authenticated pairs retired with a committed display.
    uint64_t translated_display_draws{};

    void require_shared(const gpu::metal::OrderedRuns& runs) {
        if (runs.route == gpu::metal::OrderedRuns::Route::shared) return;
        ++specialized_attempts;
        throw std::runtime_error("menu_probe_specialized_indexed");
    }
};
}
