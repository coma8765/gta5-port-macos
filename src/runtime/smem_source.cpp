#include "runtime/smem_contract.hpp"
#include "runtime/agc_first_draw_inputs.hpp"

namespace ps5::runtime::smem {

Collection collect(cpu::Engine& engine, const services::DirectMemory& direct,
                   const gpu::SubmissionCapture& capture, const DynamicAgcState& state,
                   const DynamicVertexAuthority& authority) {
    first_draw_capture_detail::validate_authority(engine, direct, capture, state, authority);
    gpu::fragment_resource::validate_capture(capture);

    // Reconstruct every event from this paused submission. The reduced
    // register stream must never come from another command buffer or frame.
    const auto frame = gpu::draw_detail::reduce_draw_frame(capture);
    const auto ranges = plan(capture, frame);
    if (ranges.size() > 8192) throw gpu::Error{"smem_range_budget", 0};
    auto staged = materialize(engine, direct, capture, state, authority, frame, ranges);

    // Publish only a complete snapshot. Coalescing can change resource
    // boundaries but must preserve all prior bytes and every planned view.
    gpu::validate_submission(staged);
    if (staged.origin != capture.origin || staged.queue_id != capture.queue_id ||
        staged.sequence != capture.sequence || staged.submit_pc != capture.submit_pc ||
        staged.commands != capture.commands || staged.vertex != capture.vertex ||
        staged.fragment != capture.fragment)
        throw gpu::Error{"smem_submission_changed", 0};
    std::vector<gpu::Snapshot> memory;
    memory.reserve(staged.resources.size());
    for (const auto& r : staged.resources) memory.push_back({r.address, r.bytes});
    for (const auto& r : capture.resources) {
        const auto bytes = gpu::resource_range(r.address, r.bytes.size(), memory);
        if (!std::ranges::equal(bytes, r.bytes))
            throw gpu::Error{"smem_snapshot_changed", 0, r.address, r.bytes.size(), "resource"};
    }
    for (const auto& r : ranges)
        (void)gpu::resource_range(r.address, r.bytes, memory);
    return {std::move(staged), ranges.size()};
}
}
