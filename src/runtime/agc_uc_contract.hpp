#pragma once
#include "runtime/agc_copy_guard.hpp"
#include "runtime/agc_uc_pair.hpp"

namespace ps5::runtime {
// Evidence only, after rejection. Read the actual memcpy arguments without
// using the selected callback's source or deriving the template from data.
inline const char* rejected_uc_copy_contract(StreamEvent previous, Service service, std::string_view reason,
        cpu::Engine& engine, const cpu::Registers& args, const RegisterList& active,
        const PublishedList& saved, uint64_t layout, uint64_t dcb,
        const PostDrawContext* state, uint64_t owner) noexcept try {
    if (previous != StreamEvent::restore_complete || service != Service::uc_copy ||
        !reason.starts_with("invalid_context_caller_frame_mismatch_uc_copy_")) return nullptr;

    const auto& list = saved.list;
    if (!list.packet || !list.table || !list.count || !list.capacity ||
        list.capacity > saved.bytes.size() / sizeof(UcPair) ||
        list.table > UINT64_MAX - list.capacity * sizeof(UcPair)) return "unavailable";
    if (active.pending || list.pending) return "pending";
    if (active.drawn || list.drawn || list.packet != active.packet || list.table != active.table ||
        list.count != active.count || list.capacity != active.capacity || list.count > list.capacity ||
        !saved.retained(engine)) return "stale";
    if (list.count == list.capacity) return "full";
    if (args.rdx != sizeof(UcPair)) return "wrong_size";
    if (args.rdi != list.table + list.count * sizeof(UcPair)) return "wrong_destination";
    if ((args.rdi > args.rsi ? args.rdi - args.rsi : args.rsi - args.rdi) < sizeof(UcPair)) return "overlap";
    if (!engine.gpu_readable(args.rdi, sizeof(UcPair)) || !dcb || dcb > UINT64_MAX - 0x41c - 3)
        return "unavailable";

    auto read = [&](uint64_t address, auto& value) {
        return address && engine.memory().read(address, {reinterpret_cast<uint8_t*>(&value), sizeof(value)})
                              == cpu::CopyResult::ok;
    };
    UcPair pattern{}, source{};
    uint32_t topology{}, value{};
    if (!read(layout, pattern) || !read(dcb + 0x41c, topology) || !read(args.rsi, source))
        return "unavailable";
    const bool matches = source == expected_uc_pair(pattern, topology);
    auto word = [&](uint64_t address) {
        uint64_t selected{};
        return read(address, selected) ? selected : uint64_t{};
    };
    if (!state || !state->selected(owner, word) || !read(state->state + 16, value))
        return matches ? "topology_match_state_unavailable" : "topology_mismatch_state_unavailable";
    const bool selected = source == expected_uc_pair(pattern, value);
    return matches ? (selected ? "both" : "topology_only") : (selected ? "state_only" : "neither");
} catch (...) {
    // A diagnostic must never replace the original rejection.
    return "unavailable";
}
}
