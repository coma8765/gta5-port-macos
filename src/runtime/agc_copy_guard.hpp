#pragma once
#include "runtime/native_startup.hpp"
#include <algorithm>

namespace ps5::runtime {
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
