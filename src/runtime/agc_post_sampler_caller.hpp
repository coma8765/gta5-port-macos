#pragma once
#include "runtime/native_startup.hpp"
#include "runtime/sampler_handoff_checks.hpp"

namespace ps5::runtime {
// These relative positions describe the existing state/topology wrapper.
// They qualify evidence at a new depth without registering a new caller.
inline void compare_post_sampler_caller(PostSamplerCopyChecks& out, const MainCall& main,
        const cpu::Exit& exit, uint64_t helper_return, uint64_t dcb, auto word, auto direct_target) {
    const auto& args = exit.state;
    constexpr uint64_t helper_rbp = 0x38, producer_rbp = 0x1a8, source_slot = 0x170;
    auto registered = [&](const PlatformCall& call) {
        return call.service == Service::uc_copy && call.trap_pc == exit.trap_pc && call.return_pc == helper_return &&
               call.callers && call.rsp <= UINT64_MAX - producer_rbp &&
               call.callers->rbp == call.rsp + helper_rbp && call.callers->parent == call.rsp + producer_rbp &&
               call.source == call.rsp + source_slot && call.length == call.callers->resume && call.output == 1;
    };
    if (args.rsp > UINT64_MAX - producer_rbp - 15 || !main.post_pixel_surface_sync) return;
    const auto& sync = *main.post_pixel_surface_sync;
    const auto expected = std::ranges::find_if(main.update_calls, registered);
    if (expected == main.update_calls.end()) return;
    const auto producer = args.rsp + producer_rbp;
    const auto update = sync.update_frame;
    const auto get = [&](uint64_t at) -> std::optional<uint64_t> {
        try { return word(at); } catch (...) { return std::nullopt; }
    };
    out.producer_slot = args.rsi == args.rsp + source_slot ? "match" : "mismatch";
    if (args.rbp != args.rsp + helper_rbp) {
        out.producer_frame = "mismatch";
        return;
    }
    const auto parent = get(args.rbp), resume = get(args.rbp + 8);
    if (!parent || !resume) {
        out.producer_frame = "unreadable";
        return;
    }
    const bool wrapper = std::ranges::any_of(main.update_calls, [&](const PlatformCall& call) {
        return registered(call) && *resume == call.callers->resume;
    });
    out.producer_frame = *parent == producer && wrapper ? "match" : "mismatch";
    if (*parent != producer || !wrapper) return;
    if (update < 0x20 || update > UINT64_MAX - 15 || (update & 7) ||
        update <= producer || update - producer > 0x218 || !sync.update_return) {
        out.update_link = "unavailable";
        return;
    }
    const auto outer = get(producer);
    const auto update_return = get(update + 8);
    if (!outer || !update_return) {
        out.update_link = "unreadable";
        return;
    }
    if (*update_return != sync.update_return) {
        out.update_link = "mismatch";
        return;
    }
    uint64_t caller = producer;
    if (*outer != update) {
        if (*outer <= producer || *outer >= update || (*outer & 7) || *outer > update - 16) {
            out.update_link = "mismatch";
            return;
        }
        const auto enclosing = get(*outer);
        if (!enclosing || *enclosing != update) {
            out.update_link = enclosing ? "mismatch" : "unreadable";
            return;
        }
        caller = *outer;
    }
    out.update_link = caller == producer ? "direct" : "one_intermediate";
    const auto edge = get(caller + 8);
    if (!edge) {
        out.outer_edge = "unreadable";
        return;
    }
    if (!sync.sampler_successor || !sync.sampler_successor->next_edges) {
        out.outer_edge = "unavailable";
        return;
    }
    const auto& edges = *sync.sampler_successor->next_edges;
    const bool first = *edge == edges.first, second = edges.second && *edge == edges.second;
    out.outer_edge = first ? "first_member" : second ? "second_member" : "mismatch";
    if (!first && !second) return;

    const auto object = get(update - 0x20);
    out.caller_object = !object ? "unreadable" : *object == dcb ? "descriptor_match" : "descriptor_mismatch";
    std::optional<uint64_t> wrapper_entry;
    try {
        for (const auto& call : main.update_calls) {
            if (!registered(call) || call.callers->resume != *resume) continue;
            const auto target = direct_target(call.callers->parent_resume);
            if (!target) continue;
            if (wrapper_entry && *wrapper_entry != *target) {
                wrapper_entry.reset();
                break;
            }
            wrapper_entry = target;
        }
    } catch (...) {
        wrapper_entry.reset();
    }
    if (caller != producer) {
        const auto call_return = get(producer + 8);
        out.intermediate_call = !call_return ? "unreadable" : "unavailable";
        if (call_return && wrapper_entry) {
            try {
                const auto target = direct_target(*call_return);
                out.intermediate_call = target ? (*target == *wrapper_entry ? "wrapper_target_match" : "mismatch")
                                               : "unavailable";
            } catch (...) {
                out.intermediate_call = "unreadable";
            }
        }
    }
    const auto member = first ? PostSamplerEdges::first_member : PostSamplerEdges::second_member;
    // Do not dereference a different receiver or treat its contents as a
    // record of the earlier indirect invocation.
    if (caller != producer || !object || *object != dcb || !dcb || dcb > UINT64_MAX - member - 7 || !wrapper_entry) {
        out.member_target = "unavailable";
        return;
    }
    const auto target = get(dcb + member);
    out.member_target = !target ? "unreadable" : *target == *wrapper_entry ? "wrapper_target_match" : "mismatch";
}
}
