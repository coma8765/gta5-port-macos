#pragma once
#include "runtime/native_startup.hpp"
#include "runtime/agc_indirect.hpp"
#include "runtime/agc_draw_auto.hpp"
#include "services/memory.hpp"
#include <algorithm>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

namespace ps5::runtime {
// The caller has already verified the packet and resolved the source.
inline uint64_t copy_register_list(cpu::Engine& engine, const cpu::Registers& args,
                                  uint64_t source, uint64_t pairs, RegisterList& active,
                                  PublishedList& saved, auto&& verify_source) {
    if (!pairs || !active.table || active.drawn || active.count > active.capacity ||
        pairs > active.capacity - active.count || active.count > (UINT64_MAX - active.table) / 8 ||
        pairs > UINT64_MAX / 8 || args.rdi != active.table + active.count * 8 ||
        args.rsi != source || args.rdx != pairs * 8)
        throw std::runtime_error("invalid_register_copy");
    verify_source();
    auto copied = active;
    copied.pending = pairs;
    const auto result = services::guest_memcpy(engine.memory(), args.rdi, args.rsi, args.rdx);
    if (saved.list.packet == active.packet && !saved.copied(engine, copied))
        throw std::runtime_error("changed_register_copy");
    active = copied;
    return result;
}

// Diagnostic only. The session already verifies each callback and advances
// its primitive index after successful return, including the CX publication.
enum class StreamEvent { none, restore_complete };

class StreamHistory {
    StreamEvent pending{};
public:
    bool returned(const MainCall& main, const std::vector<PlatformCall>& group, size_t verified) {
        constexpr std::array order{Service::interpolant, Service::prim, Service::cx_copy, Service::cx_add};
        const bool complete = &group == &main.stream_prim && verified == order.size() &&
                              std::ranges::equal(group, order, {}, &PlatformCall::service);
        pending = complete ? StreamEvent::restore_complete : StreamEvent::none;
        return complete;
    }

    StreamEvent consume(const std::stop_token& cancel) {
        const auto last = std::exchange(pending, StreamEvent::none);
        return last != StreamEvent::none && cancel.stop_requested() ? StreamEvent::none : last;
    }
};

// UC callbacks share the stack key of their registered primitive group.
// This describes the selected profile, not the actual caller.
inline const char* uc_copy_profile(const MainCall& main, const PlatformCall& call) {
    const auto* group = select_primitive_group(main, call.rsp);
    if (group == &main.nested_prim) return "_nested_primitive";
    if (group == &main.stream_prim) return "_stream_restore";
    if (group == &main.topology_update || group == &main.nested_topology ||
        group == &main.target_topology || group == &main.direct_topology) return "_topology";
    return "_other";
}

// append_uc_update takes the parent return from the group's interpolant.
// Count distinct PrimitiveCaller families, not registrations or stack depths.
inline std::string_view uc_parent_role(const MainCall& main, uint64_t observed) {
    auto matches = [&](const auto& group) {
        return group.size() == 4 && group.front().service == Service::interpolant &&
               group.front().callers && group.front().callers->parent_resume == observed;
    };
    const bool state = matches(main.prim_update) || matches(main.nested_prim) || matches(main.stream_prim);
    const bool topology = matches(main.topology_update) || matches(main.nested_topology);
    const bool target = matches(main.target_topology);
    const bool direct = matches(main.direct_topology);
    if (state + topology + target + direct > 1) return "ambiguous";
    if (state) return "state";
    if (topology) return "topology";
    if (target) return "target";
    if (direct) return "direct";
    return "unknown";
}

// Diagnose only after the frame check failed.
// CX selection also compares the wrapper with site.length. Use the selected
// metadata here so diagnostics never read the guest stack again.
inline std::string context_frame_reason(const PlatformCall& call, const MainCall& main,
                                        const PublishedDraws& published, std::string_view parent_role,
                                        StreamEvent previous) {
    const char* service;
    switch (call.service) {
    case Service::cx_copy: service = "cx_copy"; break;
    case Service::cx_add: service = "cx_add"; break;
    case Service::uc_copy: service = "uc_copy"; break;
    case Service::uc_add: service = "uc_add"; break;
    default: return "invalid_context_caller_frame";
    }
    const bool cx = call.service == Service::cx_copy || call.service == Service::cx_add;
    const auto matches = std::ranges::count_if(main.update_calls, [&](const PlatformCall& site) {
        return site.service == call.service && site.return_pc == call.return_pc && site.rsp == call.rsp &&
               (!cx || site.length == call.length);
    });
    auto reason = std::string("invalid_context_caller_frame_") + (call.callers ? "mismatch_" : "missing_") +
                  service + (matches == 0 ? "_none" : matches == 1 ? "_one" : "_multiple");
    if (call.service == Service::uc_copy) {
        // Final stream CX append after 114 pairs. Counts alone do not prove ordering or retention.
        const bool counts = published.context.list.count == 115 && published.shader.list.count == 12 &&
                            published.config.list.count == 3;
        reason += uc_copy_profile(main, call);
        reason += counts ? "_counts_match_parent_" : "_counts_differ_parent_";
        reason += parent_role;
        reason += previous == StreamEvent::restore_complete ? "_immediate_restore" : "_no_immediate_restore";
    }
    return reason;
}

// Preserve short-circuit order. A rejected service must not read a frame.
inline void require_context_caller(bool selected, const PlatformCall& call, const RegisterList& list,
                                   bool add, const cpu::Registers& state, const MainCall& main,
                                   const PublishedDraws& published, auto word,
                                   StreamEvent previous = StreamEvent::none) {
    if (!selected) throw std::runtime_error("invalid_context_caller_service");
    std::string_view parent_role = "not_evaluated";
    auto mismatch = [&](uint64_t observed) {
        if (call.service == Service::uc_copy) parent_role = uc_parent_role(main, observed);
    };
    if (!call.callers || !call.callers->matches(state, word, mismatch))
        throw std::runtime_error(context_frame_reason(call, main, published, parent_role, previous));
    if (!list.table || list.drawn) throw std::runtime_error("invalid_context_caller_list");
    if (list.count > list.capacity || call.output > list.capacity - list.count)
        throw std::runtime_error("invalid_context_caller_capacity");
    if (list.pending != (add ? call.output : 0))
        throw std::runtime_error("invalid_context_caller_pending");
}

// Check only after the profiled callers have been tried. Multiple wrappers
// share one memcpy return, including shader rebinds under a different frame.
inline bool reserved_register_copy(const MainCall& main, uint64_t ret) {
    auto reserved = [ret](const PlatformCall& site) {
        return site.return_pc == ret && (site.service == Service::cx_copy ||
               site.service == Service::sh_copy || site.service == Service::uc_copy);
    };
    return std::ranges::any_of(main.update_calls, reserved) || std::ranges::any_of(main.frame_calls, reserved);
}
}
