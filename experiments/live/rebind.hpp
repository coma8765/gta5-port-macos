#pragma once
#include "profile.hpp"
#include "runtime/native_startup.hpp"

namespace ps5::runtime::live_profile {
inline void append_rebind_group(std::vector<PlatformCall>& calls, uint64_t bias, uint64_t sp) {
    // A changed pixel shader reuses the register helpers under a different caller.
    const auto dcb = bias + 0x2d74368;
    const auto pixel = bias + 0x2d76fc8;
    const auto bind_rbp = sp + 0x178;
    auto append = [&](bool cx, uint64_t resume, bool mapped = false) {
        const PlatformCall::Callers callers{sp + 0x38, bind_rbp, bias + resume, bias + 0x1d3ea};
        calls.push_back({cx ? Service::cx_copy : Service::sh_copy, user_trap + 10,
                         bias + (cx ? 0x32372 : 0x324c2), sp, mapped ? 32ull : 0ull,
                         mapped ? sp + 0x48 : pixel, bias + resume});
        calls.back().callers = callers;
        calls.push_back({cx ? Service::cx_add : Service::sh_add, user_trap + (cx ? 162 : 168),
                         bias + (cx ? 0x32382 : 0x324d2), sp, dcb, 0, bias + resume,
                         bias + (cx ? 0x27d00 : 0x27cd0)});
        calls.back().callers = callers;
    };
    append(true, 0x268710);
    append(false, 0x268721);
    calls.push_back({Service::interpolant, user_trap + 178, bias + 0x268766,
                     sp + 0x40, dcb, bias + 0x2d76fc0, pixel, bias + 0x22c70});
    calls.back().callers = PlatformCall::Callers{bind_rbp, sp + 0x1c8, bias + 0x1d3ea, bias + 0x261637};
    append(true, 0x268802, true);
}

inline void append_pixel_rebind(std::vector<PlatformCall>& calls, uint64_t bias, uint64_t main_sp) {
    append_rebind_group(calls, bias, main_sp - 0x698);
    append_rebind_group(calls, bias, main_sp - 0x6c8);
}
}
