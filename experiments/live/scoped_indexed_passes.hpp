#pragma once
#include "scoped_indexed_draw.hpp"
#include "scoped_indexed_plan.hpp"

namespace ps5::runtime::live_profile {
// A register snapshot never authorizes a draw. Until a verified offscreen
// provider consumes it, fail at that draw without publishing the journal.
[[noreturn]] inline void reject_unbound_indexed_pass(const gpu::SubmissionCapture& capture,
                                                     const IndexedPassBindings& draw) {
    gpu::Error error{"unsupported_indexed_offscreen_draw", draw.draw};
    error.at_word("packet", capture.commands.words);
    throw error;
}

// Each draw sees the state at issue and the preceding private writes.
// No display surface, feedback pairing or completion is implied here.
inline void stage_indexed_passes(const ScopedIndexedPlan& plan, ScopedWriteSet& journal,
        auto&& clock_ticks, auto&& execute, std::span<const IndexedPassBindings> passes, auto&& render) {
    if (plan.handle || plan.offscreen_draw || plan.offscreen_dispatch || passes.empty() ||
        passes.size() != plan.draws.size())
        throw std::runtime_error("incomplete_indexed_passes");
    for (size_t i = 0; i < passes.size(); ++i)
        if (passes[i].draw != plan.draws[i])
            throw std::runtime_error("mismatched_indexed_pass");
    // Ordinals count draws alone, independently of intervening grids. A
    // future pack adapter must also bind segment, capture identity, verified
    // programs and current journal views before replaying each single draw.
    size_t ordinal = 0;
    stage_scoped_runs(plan, journal, clock_ticks, execute, [&](auto run) {
        for (size_t i = 0; i < run.size(); ++i, ++ordinal) render(passes[ordinal], ordinal);
    });
}
}
