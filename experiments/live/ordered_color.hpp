#pragma once
#include "scoped_indexed_plan.hpp"
#include "gpu/guest_surface_write.hpp"
#include "gpu/metal/ordered_runs.hpp"

#include <memory>

namespace ps5::runtime::live_profile {
// All passes share one journal. Take the original display image once, before
// rendering, so padding and the stale-write check use the same snapshot.
inline std::vector<uint8_t> stage_ordered_color(const ScopedIndexedPlan& plan, ScopedWriteSet& journal,
        gpu::TiledSurface surface, auto&& clock_ticks, auto&& execute, auto&& prepare, auto&& metadata) {
    if (bool(plan.handle) != !plan.draws.empty())
        throw std::runtime_error("incomplete_indexed_draws");
    std::unique_ptr<gpu::metal::OrderedRuns> layers;
    std::span<const uint8_t> original;
    std::vector<uint8_t> linear;
    stage_scoped_runs(plan, journal, clock_ticks, execute, [&](auto run) {
        if (!layers) {
            original = journal.capture_chain_surface(surface.address, surface.size);
            layers = prepare();
            if (!layers) throw std::runtime_error("missing_ordered_renderer");
        }
        layers->append(run.size());
        if (run.back() != plan.draws.back()) return;
        linear = layers->finish();
        std::vector<uint8_t> tiled(original.begin(), original.end());
        gpu::write_guest_surface(surface, linear, tiled);
        journal.stage_owned_chain_surface(surface.address, std::move(tiled));
        metadata();
    });
    return linear;
}
}
