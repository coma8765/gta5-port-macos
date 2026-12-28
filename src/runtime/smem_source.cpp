#include "cpu/arm_capture_refresh.hpp"
#include "runtime/smem_plan.hpp"
#include "runtime/uma_capture.hpp"
#include "runtime/agc_first_draw_inputs.hpp"
#ifdef PS5_ARM_CAPTURE_COSTS
#include "runtime/arm_capture_costs.hpp"
#endif
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace ps5::runtime::smem {

Collection collect(cpu::Engine& engine, const services::DirectMemory& direct,
                   const gpu::SubmissionCapture& capture, const DynamicAgcState& state,
                   const DynamicVertexAuthority& authority, std::size_t prefix) {
#ifdef PS5_ARM_CAPTURE_COSTS
    const auto* costs = cpu::arm_native_service_timing(engine)
        ? std::getenv("PS5_EXPERIMENT_ARM_CAPTURE_COSTS") : nullptr;
    CaptureCosts timer(costs && std::string_view(costs) == "1");
#endif
    first_draw_capture_detail::validate_authority(engine, direct, capture, state, authority);
    gpu::fragment_resource::validate_capture(capture);

    // Only the prefix inventoried by capture_dynamic_submission may
    // establish indirect register state and registered shader identity.
    if (!prefix || prefix > capture.resources.size())
        throw gpu::Error{"smem_invalid_authority", 0};
    std::vector<uint8_t> live;
    for (std::size_t i = 0; i < prefix; ++i) {
        const auto& r = capture.resources[i];
        PS5_CAPTURE_STORAGE(live.resize(r.bytes.size()));
        if (engine.memory().read(r.address, live) != cpu::CopyResult::ok || live != r.bytes)
            throw gpu::Error{"smem_stale_provenance", 0, r.address, r.bytes.size(), "resource"};
        uma::read(direct, capture, "smem_verify", r.address, live);
    }

    // Reconstruct every event from this paused submission. The reduced
    // register stream must never come from another command buffer or frame.
    std::vector<gpu::Snapshot> memory;
    memory.reserve(prefix);
    for (std::size_t i = 0; i < prefix; ++i)
        memory.push_back({capture.resources[i].address, capture.resources[i].bytes});
#ifdef PS5_ARM_CAPTURE_COSTS
    timer.through(CaptureCosts::provenance);
#endif
    const auto frame = gpu::CommandReducer{}.reduce_frame({capture.commands.words, memory},
        capture.commands.address, gpu::FramePolicy::generic);
#ifdef PS5_ARM_CAPTURE_COSTS
    timer.through(CaptureCosts::reduction);
#endif
    // A direct load can supply the descriptor for a scalar buffer read.
    // Prove those bytes first, then re-stage from the original submission
    // so the final layout and budgets cover the entire plan in one pass.
    // Resolve the first pass strictly against the registration inventory.
    // The second pass sees those exact same resources plus enrichment.
    // A second matching shader header is rejected by lookup as ambiguous.
    gpu::SubmissionCapture registered{capture.origin, capture.queue_id, capture.sequence,
        capture.submit_pc, capture.commands, {}, {},
        {capture.resources.begin(), capture.resources.begin() + prefix}};
    const bool borrow = cpu::arm_native_active(engine);
    const auto* option = borrow ? std::getenv("PS5_EXPERIMENT_ARM_SMEM_SCRATCH") : nullptr;
    const bool reuse = option && std::string_view(option) == "1";
    ProgramCopies copies;
#ifdef PS5_ARM_CAPTURE_COSTS
    timer.through(CaptureCosts::registration);
#endif
    const auto direct_reads = borrow ? plan_borrowed(registered, frame, true, copies, reuse) : roots(registered, frame);
#ifdef PS5_ARM_CAPTURE_COSTS
    timer.through(CaptureCosts::roots);
#endif
    const auto descriptors = materialize(engine, direct, capture, state, authority, prefix, frame, direct_reads);
#ifdef PS5_ARM_CAPTURE_COSTS
    timer.through(CaptureCosts::descriptors);
#endif
    auto ranges = borrow ? plan_borrowed(descriptors, frame, false, copies, reuse) : plan(descriptors, frame);
#ifdef PS5_ARM_CAPTURE_COSTS
    timer.through(CaptureCosts::plan);
#endif
    if (ranges.size() > 4096) throw gpu::Error{"smem_range_budget", 0};
    std::size_t next = 0;
    for (const auto& r : ranges) {
        if (!r.root) continue;
        if (next == direct_reads.size() || direct_reads[next++] != r)
            throw gpu::Error{"smem_root_plan_changed", 0};
    }
    if (next != direct_reads.size()) throw gpu::Error{"smem_root_plan_changed", 0};
    auto staged = materialize(engine, direct, capture, state, authority, prefix, frame, ranges);

#ifdef PS5_ARM_CAPTURE_COSTS
    timer.through(CaptureCosts::materialize);
#endif
    // Publish only a complete snapshot. Coalescing can change resource
    // boundaries but must preserve all prior bytes and every planned view.
    gpu::validate_submission(staged);
    if (staged.origin != capture.origin || staged.queue_id != capture.queue_id ||
        staged.sequence != capture.sequence || staged.submit_pc != capture.submit_pc ||
        staged.commands != capture.commands || staged.vertex != capture.vertex ||
        staged.fragment != capture.fragment)
        throw gpu::Error{"smem_submission_changed", 0};
    if (staged.resources.size() < prefix ||
        !std::equal(capture.resources.begin(), capture.resources.begin() + prefix, staged.resources.begin()))
        throw gpu::Error{"smem_provenance_changed", 0};
    memory.clear();
    memory.reserve(staged.resources.size());
    for (const auto& r : staged.resources) memory.push_back({r.address, r.bytes});
    // The authority check above is synchronous. Also require the fresh
    // descriptor bytes used by the second plan to match its final reads.
    for (const auto& r : descriptors.resources) {
        const auto bytes = gpu::resource_range(r.address, r.bytes.size(), memory);
        if (!std::ranges::equal(bytes, r.bytes))
            throw gpu::Error{"smem_snapshot_changed", 0, r.address, r.bytes.size(), "resource"};
    }
    for (const auto& r : ranges)
        (void)gpu::resource_range(r.address, r.bytes, memory);
#ifdef PS5_ARM_CAPTURE_COSTS
    timer.report(unsigned(capture.sequence));
#endif
    const auto range_count = ranges.size();
    if (uma::tracing()) {
        // Compare the full ordered plan, including pointer provenance. This
        // measures planner repetition only, independently of payload changes.
        thread_local Plan prior;
        thread_local gpu::Word queue{}, sequence{};
        const bool repeat = queue == capture.queue_id && capture.sequence > 1 &&
                            sequence == capture.sequence - 1 && prior == ranges;
        size_t bytes = 0;
        for (const auto& r : ranges) bytes += r.bytes;
        std::fprintf(stderr, "UMA_PLAN\t%u\t%zu\t%zu\t%s\n", unsigned(capture.sequence),
                     ranges.size(), bytes, ranges.empty() ? "empty" : repeat ? "repeat" : "new");
        queue = capture.queue_id;
        sequence = capture.sequence;
        prior = std::move(ranges);
    }
    if (borrow && cpu::arm_native_service_timing(engine))
        std::fprintf(stderr, "ARM_CAPTURE frame=%u program_copies_avoided=%zu bytes_avoided=%zu\n",
                     unsigned(capture.sequence), copies.avoided, copies.bytes);
    return {std::move(staged), range_count};
}
}
