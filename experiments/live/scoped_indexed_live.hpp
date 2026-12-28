#pragma once
#include "scoped_indexed_compiler.hpp"
#include "scoped_indexed_raster_queue.hpp"
#include "scoped_ordered_indexed.hpp"
#include "runtime/agc_submission.hpp"

#include <functional>

namespace ps5::runtime::live_profile {
std::optional<IndexedCompilerTools> indexed_live_tools();
IndexedMetalProvider live_indexed_provider(const IndexedCompilerJob&, const IndexedRasterQueue&);

// Borrowed only during a synchronous retained pass. The renderer must
// verify the attachment, shader and binding identities, encode every
// ordinal in order and stage its result before returning the draw count.
// The queue alone commits and retires the display. No default renderer.
struct MixedIndexedRun {
    const IndexedLiveInventory& inventory;
    const MixedIndexedBindings& bindings;
    const indexed_detail::Bank& inherited;
    std::span<const size_t> offsets;
    const ScopedIndexedWork& work;
    ScopedWriteSet& journal;
    std::stop_token stop;
};
using MixedIndexedRenderer = std::function<size_t(const MixedIndexedRun&)>;

// Owned by the graphics queue. A checkpoint without CX cannot establish
// reset, even if the next command starts with an empty restore.
class IndexedLiveQueue {
    std::optional<IndexedCompilerTools> tools;
    std::stop_token stop;
    IndexedRasterQueue raster;
    MixedIndexedRenderer retained;
public:
    IndexedLiveQueue(std::optional<IndexedCompilerTools> config, bool resumed, std::stop_token cancel,
                     MixedIndexedRenderer renderer = {})
        : tools(std::move(config)), stop(cancel),
          raster(tools && !resumed ? IndexedRasterQueue::initial() : IndexedRasterQueue{}),
          retained(std::move(renderer)) {}

    void suspend(uint32_t serial) {
        if (tools) raster = IndexedRasterQueue::after_suspend(serial);
    }

    // Ordinary work must continue when the optional context observer
    // cannot prove the successor. Independent and mixed draws require it.
    IndexedRasterQueue pending(const gpu::SubmissionCapture& capture, bool independent) const {
        if (!tools) return {};
        try {
            return raster.pending(capture);
        } catch (const gpu::Error&) {
            if (independent) throw;
            return {};
        }
    }
    // Mixed rendering cannot silently drop inherited context or use the
    // diagnostic resource projection to establish the successor.
    IndexedRasterQueue pending(const IndexedLiveInventory& inventory) const {
        return raster.pending(inventory);
    }

    void require_active() const {
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
    }

    void stage_mixed(const IndexedLiveInventory& inventory, const MixedIndexedBindings& bindings,
                     const ScopedIndexedWork& work, ScopedWriteSet& journal,
                     std::span<const size_t> offsets) const {
        const auto& plan = bindings.plan;
        require_active();
        if (work.frame != &inventory.diagnostic() || !plan.handle || offsets.empty() ||
            offsets.size() != plan.pre_wait_count || offsets.size() >= plan.draws.size() ||
            !std::ranges::equal(offsets,std::span(plan.draws).first(offsets.size())))
            throw std::runtime_error("incomplete_indexed_prefix");
        size_t next = 0;
        for (const auto& batch : bindings.prefix) {
            if (batch.first_ordinal != next || batch.passes.empty() ||
                batch.passes.size() > gpu::max_submission_resources || batch.passes.size() > offsets.size()-next ||
                !std::ranges::equal(offsets.subspan(next,batch.passes.size()),batch.passes,
                                    {},std::identity{},&IndexedPassBindings::draw))
                throw std::runtime_error("mismatched_indexed_pass");
            next += batch.passes.size();
        }
        if (next != offsets.size()) throw std::runtime_error("incomplete_indexed_prefix");
        if (!retained) reject_unbound_indexed_pass(inventory.diagnostic(),bindings.prefix.front().passes.front());
        const auto& cx = raster.inherited(inventory.diagnostic());
        if (retained({inventory,bindings,cx,offsets,work,journal,stop}) != offsets.size())
            throw std::runtime_error("incomplete_indexed_prefix");
        require_active();
    }

    // Only the fresh graphics executor can prove a taken child restored
    // its parent. History errors precede pinning. Journal protection and
    // commit errors must escape and abort the transaction.
    [[nodiscard]] IndexedRasterQueue pending_initial(const gpu::SubmissionCapture& capture,
                                                      ScopedWriteSet& journal) const {
        if (!tools) return {};
        try {
            return raster.pending_initial(capture,journal);
        } catch (const gpu::Error&) {
            return {};
        }
    }

    void publish(IndexedRasterQueue next) { raster = std::move(next); }

    void retired_other(const gpu::SubmissionCapture& capture, bool complete_parent) {
        if (tools && capture.queue_id == 1)
            publish(complete_parent ? pending(capture,false) : IndexedRasterQueue{});
    }

    // Called only after dependency capture and pass reduction. The private
    // job directory must outlive every synchronous read of either stage.
    void stage(cpu::Engine& engine, const services::ScopedMap& mappings,
            const gpu::SubmissionCapture& capture, uint64_t descriptor, const ScopedIndexedPlan& plan,
            ScopedWriteSet& journal, auto&& ticks, ScopedIndexedWork& work,
            std::span<const IndexedPassBindings> passes) const {
        if (passes.empty() || plan.handle || plan.offscreen_draw || plan.offscreen_dispatch ||
            !std::ranges::equal(plan.draws,passes,{},std::identity{},&IndexedPassBindings::draw))
            throw std::runtime_error("incomplete_indexed_passes");
        if (!tools) reject_unbound_indexed_pass(capture,passes.front());
        raster.inherited(capture);
        // Indexed dependency capture adds resources after the initial AGC
        // check. Keep descriptor padding out of the compiler input too.
        for (const auto& r : capture.resources)
            exclude_agc_descriptor(descriptor,r.address,r.bytes.size());
        IndexedCompilerJob job(*tools,capture,plan.draws,stop);
        const auto provider = live_indexed_provider(job,raster);
        if (!provider.draw()) throw std::runtime_error("indexed_metal_unavailable");
        stage_ordered_indexed(engine,mappings,capture,descriptor,plan,journal,ticks,work,passes,provider.draw());
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
    }
};
}
