#pragma once

#include "runtime/agc_submit.hpp"
#include "scoped_chain.hpp"
#include "services/scoped_map.hpp"
#include "services/scoped_agc.hpp"
#include "services/extra_driver.hpp"

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8 Submit/src/Acb.cpp and Driver/Queues/SubmissionRing.hpp.
// Guest compute queue indices are preserved in PS5S with its one-based bias.
inline constexpr std::string_view submit_acb_nid = services::submit_acb;
inline constexpr uint32_t compute_begin = services::compute_queue_begin, compute_end = services::compute_queue_end;

// AnyPS5 7251c7a8 Driver/Queues/Submission.cpp:1131. A suspend
// boundary consumes a graphics queue serial. All prior scoped work has
// retired synchronously, so no worker wait or interrupt is due.
inline uint32_t scoped_suspend_point(const services::ScopedAgc& agc,
                                     std::array<uint32_t, compute_end>& serials,
                                     uint64_t& points, auto& stream) {
    if (!agc.initialized()) throw std::runtime_error("invalid_agc_setup");
    ++serials[0];
    if (stream) stream->suspend(serials[0]);
    ++points;
    return 0;
}

// The paused scoped dispatcher has qualified the catalog, live relocation
// and saved continuation. Accept both eager and PLT function references.
inline constexpr std::string_view submit_agr_nid = services::submit_agr;
inline gpu::SubmissionCapture scoped_submit_packet(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedAgc& agc, std::string_view nid, const loader::Binding& b,
        uint64_t pc, uint64_t caller, const cpu::Registers& args, gpu::Word sequence) {
    const bool compute = nid == submit_acb_nid;
    if (!compute && nid != submit_agr_nid && nid != submit_dcb_nid)
        throw std::invalid_argument("invalid_submit_dcb_site");
    if (!pc || pc == UINT64_MAX || !caller || caller == UINT64_MAX || !b.target ||
        !services::resolved_function_binding(b, pc, "libSceAgcDriver.prx", nid))
        throw std::invalid_argument(compute ? "invalid_submit_acb_site" : "invalid_submit_dcb_site");

    auto packet = args;
    uint32_t queue = 0;
    if (compute) {
        queue = uint32_t(args.rdi);
        if (queue < compute_begin || queue >= compute_end)
            throw std::runtime_error("invalid_acb_queue");
        packet.rdi = args.rsi;
    }
    SubmissionRanges ranges{};
    try {
        ranges = read_submit_dcb(engine, pc, packet);
    } catch (gpu::Error& error) {
        error.queue_id = queue + 1;
        if (sequence) error.draw_index = sequence - 1;
        throw;
    }
    ranges.queue_id = queue + 1;
    return snapshot_agc_submission(engine, pc, sequence, ranges, packet.rdi, mappings, agc.initialized());
}
}
