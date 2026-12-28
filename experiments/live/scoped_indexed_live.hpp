#pragma once
#include "scoped_indexed_compiler.hpp"
#include "scoped_indexed_raster_queue.hpp"
#include "scoped_ordered_indexed.hpp"
#include "runtime/agc_submission.hpp"

namespace ps5::runtime::live_profile {
std::optional<IndexedCompilerTools> indexed_live_tools();
IndexedMetalProvider live_indexed_provider(const IndexedCompilerJob&, const IndexedRasterQueue&);

// Owned by the graphics queue. A checkpoint without CX cannot establish
// reset, even if the next command starts with an empty restore.
class IndexedLiveQueue {
    std::optional<IndexedCompilerTools> tools;
    std::stop_token stop;
    IndexedRasterQueue raster;
public:
    IndexedLiveQueue(std::optional<IndexedCompilerTools> config, bool resumed, std::stop_token cancel)
        : tools(std::move(config)), stop(cancel),
          raster(tools && !resumed ? IndexedRasterQueue::initial() : IndexedRasterQueue{}) {}

    void suspend(uint32_t serial) {
        if (tools) raster = IndexedRasterQueue::after_suspend(serial);
    }

    // Ordinary work must continue when the optional context observer
    // cannot prove the successor. Only an independent draw requires it.
    IndexedRasterQueue pending(const gpu::SubmissionCapture& capture, bool independent) const {
        if (!tools) return {};
        try {
            return raster.pending(capture);
        } catch (const gpu::Error&) {
            if (independent) throw;
            return {};
        }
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
