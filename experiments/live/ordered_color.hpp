#pragma once
#include "indexed_dispatch_audit.hpp"
#include "scoped_indexed_plan.hpp"
#include "gpu/guest_surface_write.hpp"
#include "../gpu/scoped_indexed.hpp"
#include "../gpu/realtime_surface_write.hpp"

#include <concepts>
#include <memory>

namespace ps5::runtime::live_profile {
// scoped_indexed_draws has verified BGRA8, single sample, both zero
// clear words and full RGBA exports. Only uniform CMASK states are known.
inline auto with_display_load(ScopedWriteSet& journal, gpu::TiledSurface surface,
        std::span<const uint8_t> original, uint64_t mask, size_t mask_size,
        auto&& prepare) {
    if (surface != gpu::rgba_tiles(surface.address, surface.width, surface.height) ||
        original.size() != surface.size)
        throw std::runtime_error("invalid_indexed_display_surface");
    const auto load = journal.stage_color_mask(mask, mask_size, surface.address);
    std::vector<uint8_t> rows;
    gpu::metal::InitialColor8 initial;
    if (load == ScopedWriteSet::ColorLoad::preserve) {
        rows.resize(size_t(surface.row_bytes()) * surface.height);
        gpu::realtime_detail::unpack_attachment(surface, original, rows);
        initial = rows;
    }
    return prepare(initial,load == ScopedWriteSet::ColorLoad::require_overwrite);
}

inline auto prepare_indexed_display(ScopedWriteSet& journal, gpu::TiledSurface surface,
        std::span<const uint8_t> original, uint64_t mask, size_t mask_size,
        std::span<const gpu::ScopedIndexedDraw> inputs) {
    return with_display_load(journal,surface,original,mask,mask_size,[&](auto initial,bool overwrite) {
        return gpu::prepare_indexed_runs(surface.width,surface.height,inputs,initial,overwrite);
    });
}

namespace ordered_color_detail {
// All passes share one journal. Take the original display image once, before
// rendering, so padding and the stale-write check use the same snapshot.
inline std::vector<uint8_t> stage_display(const ScopedIndexedPlan& plan, ScopedWriteSet& journal,
        gpu::TiledSurface surface, auto&& prepare, IndexedDispatchAudit* audit, auto&& stage) {
    std::unique_ptr<gpu::metal::OrderedRuns> layers;
    std::span<const uint8_t> original;
    std::vector<uint8_t> linear;
    stage([&](auto run) {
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
} // namespace ordered_color_detail

inline std::vector<uint8_t> stage_ordered_color(const ScopedIndexedPlan& plan, ScopedWriteSet& journal,
        gpu::TiledSurface surface, auto&& clock_ticks, auto&& execute, auto&& prepare,
        IndexedDispatchAudit* audit = nullptr) {
    if (bool(plan.handle) != !plan.draws.empty())
        throw std::runtime_error("incomplete_indexed_draws");
    return ordered_color_detail::stage_display(plan, journal, surface, prepare, audit, [&](auto display) {
        stage_scoped_runs(plan, journal, clock_ticks, execute, display);
    });
}

// The mixed walker validates the split before invoking either owner. Defer
// display preparation until the first display run so it sees prefix writes.
// The renderer borrows only the display suffix, across all its sync breaks.
inline std::vector<uint8_t> stage_ordered_color(const ScopedIndexedPlan& plan, ScopedWriteSet& journal,
        gpu::TiledSurface surface, auto&& clock_ticks, auto&& execute, auto&& offscreen,
        auto&& prepare, IndexedDispatchAudit* audit = nullptr)
    requires std::invocable<decltype(prepare)&, std::span<const uint8_t>, std::span<const size_t>> {
    auto prepare_display = [&](auto original) {
        return prepare(original, std::span(plan.draws).subspan(plan.pre_wait_count));
    };
    return ordered_color_detail::stage_display(plan, journal, surface, prepare_display, audit, [&](auto display) {
        stage_scoped_runs(plan, journal, clock_ticks, execute, offscreen, display);
    });
}
}
