#pragma once
#include "scoped_indexed_compiler.hpp"
#include "scoped_indexed_compiler_window.hpp"
#include "scoped_indexed_raster_queue.hpp"
#include "scoped_ordered_indexed.hpp"
#include "runtime/agc_submission.hpp"

#include <functional>
#include "gpu/metal/ordered_runs.hpp"

namespace ps5::runtime::live_profile {
std::optional<IndexedCompilerTools> indexed_live_tools(
    const std::filesystem::path& window_exporter = {}, const std::filesystem::path& window_store = {});
IndexedMetalProvider live_indexed_provider(const IndexedCompilerJob&, const IndexedRasterQueue&);

// Only the exact last dispatch can hand its private image to the prefix.
// A second candidate makes this single-attachment route ambiguous. Other
// compute work still stages normally, without granting replacement authority.
class MixedDenseHandoff {
    friend struct MixedIndexedRun;
    ScopedWriteSet& journal;
    ScopedIndexedWork& work;
    const ScopedIndexedPlan& plan;
    mutable std::optional<ScopedWriteSet::DenseProducer> token;
    size_t candidates{}, index{};

    ScopedWriteSet::DenseProducer take(size_t draw,
            gpu::BufferRange color, uint32_t width, uint32_t height, uint32_t layout) const {
        if (!token || candidates != 1 || index+1 != work.next || work.next != work.launches.size() ||
            work.next != plan.dispatches.size() || plan.draws.empty() || draw != plan.draws.front())
            throw gpu::Error{"invalid_mixed_dense_producer",draw};
        const auto& state = work.launches[index].state;
        const auto& user = state.user;
        const uint64_t address = (uint64_t(user[0])<<8) | (uint64_t(user[1]&255)<<40);
        if (state.offset != plan.dispatches[index] || color.address != address || layout != user[3] ||
            width != 1+(user[1]>>30)+((user[2]&4095)<<2) || height != 1+(user[2]>>14) ||
            color.bytes != size_t(width)*height*4)
            throw gpu::Error{"mismatched_mixed_dense_image",draw};
        // The parser checked the global acquire fields. Require the complete
        // packet after DISPATCH_DIRECT and before the very first draw.
        if (!std::ranges::any_of(plan.effects,[&](const auto& step) {
                return step.kind == SyncStep::acquire && step.length == 8 &&
                       (step.value == 0x103c0 || step.value == 0x103e0) &&
                       step.offset >= state.offset+5 && step.offset < draw && draw-step.offset >= 8;
            }))
            throw gpu::Error{"missing_indexed_pass_acquire",draw};
        return *std::exchange(token,std::nullopt);
    }
public:
    MixedDenseHandoff(ScopedWriteSet& writes, ScopedIndexedWork& launches, const ScopedIndexedPlan& ordered)
        : journal(writes), work(launches), plan(ordered) {}
    MixedDenseHandoff(const MixedDenseHandoff&) = delete;

    void stage(cpu::Engine& engine, const services::ScopedMap& mappings,
               const gpu::SubmissionCapture& capture, size_t offset) {
        auto execute = [&] { work.stage(engine,mappings,capture,journal,offset); };
        if (work.frame != &capture || work.next >= work.launches.size())
            throw std::runtime_error("invalid_mixed_dense_handoff");
        const auto& launch = work.launches.at(work.next);
        const auto at = launch.state.offset;
        const auto& words = capture.commands.words;
        if (launch.copy || launch.state.user[3] != 0xd1b00f2e ||
            !decode_scoped_image_store(launch.state.code) || at >= words.size() ||
            words.size()-at < 5 || (words[at+1] <= 1 && words[at+2] <= 1)) {
            execute();
            return;
        }
        // stage_scoped_compute verifies the full descriptor and grid.
        index = work.next;
        if (offset != at || !work.scalar_inputs)
            throw std::runtime_error("invalid_mixed_dense_handoff");
        token = journal.stage_tiled_compute(*work.scalar_inputs,launch.state);
        ++work.next;
        ++candidates;
    }
};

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
    const MixedDenseHandoff& handoff;
    // Project from the queue-owned reducer and the same live registry.
    std::function<IndexedCompilerWindow(size_t,size_t)> project;

    // The renderer supplies its independently verified attachment and
    // corresponding T# layout word. Reading bytes alone grants no token.
    ScopedWriteSet::DenseProducer dense_producer(gpu::BufferRange color,
            uint32_t width, uint32_t height, uint32_t layout) const {
        if (&handoff.journal != &journal || &handoff.work != &work ||
            &handoff.plan != &bindings.plan || offsets.empty())
            throw std::runtime_error("invalid_mixed_dense_handoff");
        return handoff.take(offsets.front(),color,width,height,layout);
    }
};
using MixedIndexedRenderer = std::function<size_t(const MixedIndexedRun&)>;

MixedIndexedRenderer live_mixed_renderer(const std::optional<IndexedCompilerTools>&);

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

    // The scoped archive identity distinguishes indexed sessions. Leave
    // the no-tools wire unchanged and never serialize compiler objects.
    void checkpoint(auto& ar, uint32_t graphics_serial) {
        if (tools) raster.checkpoint(ar,graphics_serial);
    }

    template<class A> void checkpoint(A& ar, uint32_t sequence, uint32_t suspended) {
        bool enabled = tools.has_value();
        ar(enabled);
        if (enabled != tools.has_value()) throw std::runtime_error("checkpoint_indexed_tools");
        if (enabled) raster.checkpoint(ar, sequence, suspended);
    }

    void suspend(uint32_t serial) {
        if (tools) raster = IndexedRasterQueue::after_suspend(serial);
    }

    // Ordinary work must continue when the optional context observer
    // cannot prove the successor. Independent and mixed draws require it.
    IndexedRasterQueue pending(const gpu::SubmissionCapture& capture, bool independent,
                               const IndexedLiveInventory* inventory = nullptr) const {
        if (!tools) return {};
        try {
            return inventory ? raster.pending(*inventory) : raster.pending(capture);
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

    bool has_compiler() const { return tools.has_value(); }

    using Projection = std::function<IndexedCompilerWindow(size_t,size_t)>;
    std::unique_ptr<gpu::metal::OrderedRuns> display(const IndexedLiveInventory&,
        const MixedIndexedBindings&, ScopedWriteSet&, gpu::TiledSurface,
        gpu::metal::InitialColor8, Projection) const;

    std::stop_token cancellation() const { return stop; }

    void require_active() const {
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
    }

    void stage_mixed(const IndexedLiveInventory& inventory, const MixedIndexedBindings& bindings,
                     const ScopedIndexedWork& work, ScopedWriteSet& journal,
                     std::span<const size_t> offsets, MixedDenseHandoff& handoff, auto&& project) const {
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
        if (retained({inventory,bindings,cx,offsets,work,journal,stop,handoff,project}) != offsets.size())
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
            std::span<const IndexedPassBindings> passes, const IndexedCommandChain* chain = nullptr) const {
        if (passes.empty() || plan.handle || plan.offscreen_draw || plan.offscreen_dispatch ||
            !std::ranges::equal(plan.draws,passes,{},std::identity{},&IndexedPassBindings::draw))
            throw std::runtime_error("incomplete_indexed_passes");
        if (!tools) reject_unbound_indexed_pass(capture,passes.front());
        raster.inherited(capture);
        // Indexed dependency capture adds resources after the initial AGC
        // check. Keep descriptor padding out of the compiler input too.
        for (const auto& r : capture.resources)
            exclude_agc_descriptor(descriptor,r.address,r.bytes.size());
        std::span<const uint32_t> link;
        if (chain) {
            chain->validate_inputs(capture);
            chain->verify(engine,mappings,descriptor);
            link = chain->independent_link();
        }
        IndexedCompilerJob job(*tools,capture,plan.draws,stop,link);
        const auto provider = live_indexed_provider(job,raster);
        if (!provider.draw()) throw std::runtime_error("indexed_metal_unavailable");
        stage_ordered_indexed(engine,mappings,capture,descriptor,plan,journal,ticks,work,passes,provider.draw());
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
    }
};
}
