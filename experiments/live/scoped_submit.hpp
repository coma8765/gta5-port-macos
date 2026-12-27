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
template<bool compute, bool agr = false>
inline gpu::SubmissionCapture scoped_submit_packet(cpu::Engine& engine, const services::ScopedMap& mappings,
                                             const loader::Binding& b, uint64_t pc, uint64_t caller,
                                             const cpu::Registers& args) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    const auto matches = [&](const loader::SymbolIdentity& id) {
        return id.module == "libSceAgcDriver.prx" && id.abi == 0x209 && id.version == "257/1" &&
               id.kind == loader::SymbolKind::function && id.identifier == b.symbol;
    };
    if (!pc || pc == UINT64_MAX || !caller || caller == UINT64_MAX || !b.target ||
        b.deferred || b.addend || (b.type != 1 && b.type != 6 && b.type != 7) ||
        b.decision != loader::BindingDecision::bound || b.value != pc || !b.selected ||
        b.selected->source != loader::ProviderSource::runtime || b.selected->address != pc ||
        b.symbol.size() != 15 || !b.symbol.starts_with(compute ? submit_acb_nid : agr ? submit_agr_nid : std::string_view(submit_dcb_nid)) ||
        b.symbol[11] != '#' || b.symbol[13] != '#' ||
        alphabet.find(b.symbol[12]) == alphabet.npos || alphabet.find(b.symbol[14]) == alphabet.npos ||
        !matches(b.required) || !matches(b.selected->identity))
        throw std::invalid_argument(compute ? "invalid_submit_acb_site" : "invalid_submit_dcb_site");

    auto packet = args;
    uint32_t queue = 0;
    if constexpr (compute) {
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
        throw;
    }
    ranges.queue_id = queue + 1;
    const auto [address, size] = ranges.commands;
    if (!mappings.owns_virtual(address, size)) {
        gpu::Error error{"unowned_dcb_range", 0, address, size, "metadata"};
        error.queue_id = ranges.queue_id;
        error.submit_pc = pc;
        error.draw_index = 0;
        throw error;
    }
    // Snapshot while paused. The dispatcher owns execution and sequencing.
    return snapshot_submission(engine.memory(), gpu::Origin::live, pc, 1, ranges);
}

inline gpu::SubmissionCapture scoped_submit(cpu::Engine& engine, const services::ScopedMap& mappings,
                                             const loader::Binding& b, uint64_t pc, uint64_t caller,
                                             const cpu::Registers& args) {
    return scoped_submit_packet<false>(engine, mappings, b, pc, caller, args);
}

inline gpu::SubmissionCapture scoped_submit_acb(cpu::Engine& engine, const services::ScopedMap& mappings,
                                                const loader::Binding& b, uint64_t pc, uint64_t caller,
                                                const cpu::Registers& args) {
    return scoped_submit_packet<true>(engine, mappings, b, pc, caller, args);
}
}
