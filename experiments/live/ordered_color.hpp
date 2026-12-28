#pragma once
#include "scoped_indexed_plan.hpp"
#include "gpu/guest_surface_write.hpp"
#include "../gpu/scoped_indexed.hpp"
#include "../gpu/realtime_surface_write.hpp"

#include <memory>

namespace ps5::runtime::live_profile {
// scoped_indexed_draws has verified BGRA8, single sample, both zero
// clear words and full RGBA exports. Only uniform CMASK states are known.
inline auto prepare_indexed_display(ScopedWriteSet& journal, gpu::TiledSurface surface,
        std::span<const uint8_t> original, uint64_t mask, size_t mask_size,
        std::span<const gpu::ScopedIndexedDraw> inputs) {
    if (surface != gpu::rgba_tiles(surface.address, surface.width, surface.height) ||
        original.size() != surface.size)
        throw std::runtime_error("invalid_indexed_display_surface");
    const auto load = journal.stage_color_mask(mask, mask_size);
    std::vector<uint8_t> rows;
    gpu::metal::InitialColor8 initial;
    if (load == ScopedWriteSet::ColorLoad::preserve) {
        rows.resize(size_t(surface.row_bytes()) * surface.height);
        gpu::realtime_detail::unpack_attachment(surface, original, rows);
        initial = rows;
    }
    return gpu::prepare_indexed_runs(surface.width, surface.height, inputs, initial);
}

// Probe state belongs to this execution only. Provider calls and checked CPU
// continuations do not select a graphics renderer.
struct IndexedDispatchAudit {
    uint64_t shared_flips{}, specialized_attempts{}, cpu_feedback_draws{};

    void require_shared(const gpu::metal::OrderedRuns& runs) {
        if (runs.route == gpu::metal::OrderedRuns::Route::shared) return;
        ++specialized_attempts;
        throw std::runtime_error("menu_probe_specialized_indexed");
    }
};

// All passes share one journal. Take the original display image once, before
// rendering, so padding and the stale-write check use the same snapshot.
inline std::vector<uint8_t> stage_ordered_color(const ScopedIndexedPlan& plan, ScopedWriteSet& journal,
        gpu::TiledSurface surface, auto&& clock_ticks, auto&& execute, auto&& prepare,
        IndexedDispatchAudit* audit = nullptr) {
    if (bool(plan.handle) != !plan.draws.empty())
        throw std::runtime_error("incomplete_indexed_draws");
    std::unique_ptr<gpu::metal::OrderedRuns> layers;
    std::span<const uint8_t> original;
    std::vector<uint8_t> linear;
    stage_scoped_runs(plan, journal, clock_ticks, execute, [&](auto run) {
        if (!layers) {
            original = journal.capture_chain_surface(surface.address, surface.size);
            layers = prepare(original);
            if (!layers) throw std::runtime_error("missing_ordered_renderer");
            if (audit) audit->require_shared(*layers);
        }
        layers->append(run.size());
        if (run.back() != plan.draws.back()) return;
        linear = layers->finish();
        std::vector<uint8_t> tiled(original.begin(), original.end());
        gpu::write_guest_surface(surface, linear, tiled);
        journal.stage_owned_chain_surface(surface.address, std::move(tiled));
    });
    return linear;
}
}
