#pragma once
#include "gpu/capture_draw_inputs.hpp"
#include "services/direct_memory.hpp"

namespace ps5::runtime {
// Diagnostic capture only. The caller must hold the guest paused, with
// engine, session allocations and the preflighted DCB, tables and registered
// shader snapshots from this same boundary. Origin alone cannot prove this.
// Never call on imported PS5S data or after guest execution has resumed.
[[nodiscard]] inline gpu::SubmissionCapture capture_agc_draw_inputs(
        cpu::Engine& engine, const services::DirectMemory& direct,
        const gpu::SubmissionCapture& capture, uint64_t dcb_top) {
    using namespace gpu;
    if (capture.origin != Origin::live) throw Error{"expected_live_submission", 8};

    // Use the paused session descriptor, never the submitted packet length.
    const auto bottom = capture.commands.address;
    if (dcb_top <= bottom || !direct.mapped(bottom, dcb_top - bottom))
        throw Error{"unverified_dcb", 0};

    // Resolve registered programs and exact scalar intervals before
    // authorizing any reads. This includes already captured inputs.
    const auto plan = draw_requirements(capture);
    for (std::size_t i = 0; i < plan.ranges.size(); ++i) {
        const auto& [address, size, captured] = plan.ranges[i];
        // The DCB includes its inactive gap and every tail slot. An
        // existing register snapshot cannot double as scalar provenance.
        if (address < dcb_top && (address >= bottom || bottom - address < size))
            throw Error{"draw_input_dcb_alias", i, address, size, "resource"};
        // Only complete planned DWORD, DWORDX2 and color DWORDX4 loads.
        // The phase and color may share a descriptor but are separate reads.
        if ((size != 4 && size != 8 && size != 16) || !direct.gpu_contains(address, size))
            throw Error{"unowned_draw_input", i, address, size, "resource"};
        if (!engine.gpu_readable(address, size))
            throw Error{"draw_input_not_visible", i, address, size, "resource"};
    }

    // The generic staging path checks the entire layout, aliases, writes
    // and budgets before invoking the provider for any missing interval.
    auto read = [&](Address address, std::size_t size) {
        const auto it = std::ranges::find(plan.ranges, address, &DrawRange::address);
        if (it == plan.ranges.end() || it->size != size)
            throw Error{"unexpected_draw_input", 0, address, size, "resource"};
        const std::size_t index = it - plan.ranges.begin();
        Resource result{address, std::vector<uint8_t>(size)};
        if (engine.memory().read(address, result.bytes) != cpu::CopyResult::ok)
            throw Error{"unreadable_draw_input", index, address, size, "resource"};
        return result;
    };
    auto staged = capture_draw_inputs(capture, read);

    // Existing bytes may be a subrange of a larger snapshot. Compare
    // exactly the active load and discard all staged data on mismatch.
    std::vector<Snapshot> snapshots;
    for (const auto& r : capture.resources) snapshots.push_back({r.address, r.bytes});
    for (std::size_t i = 0; i < plan.ranges.size(); ++i) {
        const auto& [address, size, captured] = plan.ranges[i];
        if (!captured) continue;
        const auto expected = resource_range(address, size, snapshots);
        if (!std::ranges::equal(expected, read(address, size).bytes))
            throw Error{"stale_draw_input", i, address, size, "resource"};
    }
    return staged;
}
}
