#pragma once
#include "runtime/native_startup.hpp"
#include "runtime/agc_indirect.hpp"
#include <algorithm>
#include <span>
#include <string>

namespace ps5::runtime {
// Diagnose the static update registry only, after the frame check failed.
// CX selection also compares the wrapper with site.length. Use the selected
// metadata here so diagnostics never read the guest stack again.
inline std::string context_frame_reason(const PlatformCall& call, std::span<const PlatformCall> updates) {
    const char* service;
    switch (call.service) {
    case Service::cx_copy: service = "cx_copy"; break;
    case Service::cx_add: service = "cx_add"; break;
    case Service::uc_copy: service = "uc_copy"; break;
    case Service::uc_add: service = "uc_add"; break;
    default: return "invalid_context_caller_frame";
    }
    const bool cx = call.service == Service::cx_copy || call.service == Service::cx_add;
    const auto matches = std::ranges::count_if(updates, [&](const PlatformCall& site) {
        return site.service == call.service && site.return_pc == call.return_pc && site.rsp == call.rsp &&
               (!cx || site.length == call.length);
    });
    return std::string("invalid_context_caller_frame_") + (call.callers ? "mismatch_" : "missing_") +
           service + (matches == 0 ? "_none" : matches == 1 ? "_one" : "_multiple");
}

// Preserve short-circuit order. A rejected service must not read a frame.
inline void require_context_caller(bool selected, const PlatformCall& call, const RegisterList& list,
                                   bool add, const cpu::Registers& state, std::span<const PlatformCall> updates,
                                   auto word) {
    if (!selected) throw std::runtime_error("invalid_context_caller_service");
    if (!call.callers || !call.callers->matches(state, word))
        throw std::runtime_error(context_frame_reason(call, updates));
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
