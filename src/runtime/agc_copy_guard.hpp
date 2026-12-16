#pragma once
#include "runtime/native_startup.hpp"
#include "runtime/agc_indirect.hpp"
#include <algorithm>

namespace ps5::runtime {
// Preserve short-circuit order. A rejected service must not read a frame.
inline void require_context_caller(bool selected, const PlatformCall& call, const RegisterList& list,
                                   bool add, const cpu::Registers& state, auto word) {
    if (!selected) throw std::runtime_error("invalid_context_caller_service");
    if (!call.callers || !call.callers->matches(state, word))
        throw std::runtime_error("invalid_context_caller_frame");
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
