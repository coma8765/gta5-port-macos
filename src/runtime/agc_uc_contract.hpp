#pragma once
#include "runtime/agc_copy_guard.hpp"
#include "runtime/agc_uc_pair.hpp"
#include "runtime/agc_direct.hpp"
#include "runtime/agc_topology.hpp"
#include "runtime/restore_checks.hpp"

namespace ps5::runtime {
// The restore frame may have been reused. Its current contents and the
// command buffer must be reported separately from the active pass.
inline RestoreChecks compare_restore(cpu::Engine& engine, const MainCall& main,
        const MainCall::SurfacePass* active, const MainCall::SurfacePass* next,
        const MainCall::SurfacePass* pending, uint64_t dcb, uint64_t base,
        uint64_t restart_end, const PixelCursor& cursor, auto&& word) noexcept {
    RestoreChecks result{active == &main.stream_restore, next != nullptr, pending != nullptr};
    const auto& context = main.stream_restore.context;
    if (result.stream_restore && context.sp && context.resume && context.state &&
        main.context_return && main.nested_surface.storage && dcb) {
        try {
            result.context = context.matches(context.sp, main.context_return, main.nested_surface.storage,
                                             dcb, word);
        } catch (...) {
            // Unreadable context. Preserve the rejection and check the DCB independently.
        }
    }
    const auto& wrapper = context.wrapper;
    if (result.stream_restore && context.sp && main.nested_surface.storage &&
        wrapper.resume && wrapper.target && wrapper.slot && wrapper.outer) {
        try {
            result.wrapper = context.wrapper_matches(main.nested_surface.storage, word);
        } catch (...) {
            // An unreadable wrapper does not change the original rejection.
        }
    }
    if (!dcb || !base || !restart_end || !cursor.end || !cursor.table) return result;
    try {
        if (cursor.end != restart_end) result.command_buffer = false;
        else if (valid_command_buffer(engine, dcb, base, restart_end, false, cursor.table))
            result.command_buffer = true;
        else {
            // The existing predicate also returns false for a failed header read.
            std::array<uint8_t, 32> header{};
            if (engine.memory().read(dcb, header) == cpu::CopyResult::ok)
                result.command_buffer = false;
        }
    } catch (...) {
        // Diagnostic failures leave this check unavailable.
    }
    return result;
}

// Necessary conditions only. Unreadable inputs leave just that observation
// unavailable. Never use these results to authorize a service.
inline void compare_uc_operation(RestoreChecks& checks, cpu::Engine& engine, const MainCall& main,
        const PlatformCall& call, const cpu::Registers& args, uint64_t dcb, auto&& word) noexcept {
    checks.source.reset();
    checks.target.reset();
    checks.topology.reset();
    if (call.service != Service::uc_copy) return;
    if (call.output == 1 && call.source && args.rsi)
        checks.source = args.rsi == call.source;
    const auto owner = main.nested_surface.storage;
    if (!checks.stream_restore || !owner) return;
    const auto& post = main.stream_restore.context;
    const auto& wrapper = post.wrapper;
    if (wrapper.slot && wrapper.target && owner <= UINT64_MAX - wrapper.slot &&
        owner + wrapper.slot <= UINT64_MAX - 7) {
        try {
            checks.target = word(owner + wrapper.slot) == wrapper.target;
        } catch (...) {
            // The topology data may still be readable.
        }
    }
    const uint64_t slot = 0x948 + uint64_t(post.selector) * 32 + 8;
    if (!post.state || !args.rsp || args.rsp > UINT64_MAX - 0x2a8 || !dcb ||
        dcb > UINT64_MAX - 0x41c - 3 || owner > UINT64_MAX - slot - 7) return;
    try {
        bool available = true;
        auto read = [&](uint64_t at, auto& value) {
            available = engine.memory().read(at, {reinterpret_cast<uint8_t*>(&value), sizeof(value)})
                        == cpu::CopyResult::ok;
            return available;
        };
        const TopologyState data{args.rsp, dcb, post.selector, post.selector == 0x28};
        uint64_t state{};
        const bool matches = data.selected(read, owner, slot, post.state) &&
                             data.inputs(read, state) && state == owner && data.mode(read, state);
        if (available) checks.topology = matches;
    } catch (...) {
        // Preserve the original failure.
    }
}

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
