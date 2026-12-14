#pragma once
#include "profile.hpp"
#include "runtime/native_startup.hpp"

namespace ps5::runtime::live_profile {
inline void append_post_pixel(std::vector<PlatformCall>& calls, uint64_t bias, uint64_t main_sp) {
    // Each wrapper passes a single guest-built pair to the current CX table.
    // Keep both the register helper's caller and the enclosing frame's return.
    const auto sp = main_sp - 184;
    auto append = [&](uint64_t resume, uint64_t parent_resume) {
        const PlatformCall::Callers callers{sp + 0x38, sp + 0x68, bias + resume, bias + parent_resume};
        calls.push_back({Service::cx_copy, user_trap + 10, bias + 0x32372, sp, 1, sp + 0x50, bias + resume});
        calls.back().callers = callers;
        calls.push_back({Service::cx_add, user_trap + 162, bias + 0x32382, sp,
                         bias + 0x2d74368, 0, bias + resume, bias + 0x27d00});
        calls.back().callers = callers;
    };
    append(0x266fa0, 0x1a4d7);
    append(0x26a3f0, 0x1a4f5);
    append(0x26b131, 0x1a505);

    calls.push_back({Service::pixel_direct, user_trap + 180, bias + 0x22db2,
                     main_sp - 248, bias + 0x2d74368, bias + 0x24793, bias + 0x1a548, bias + 0x23010});
    calls.push_back({Service::payload, user_trap + 182, bias + 0x247a0,
                     main_sp - 216, main_sp - 200, 0, 0, bias + 0x27e00});

    // The game update clears three distinct records before dispatching its callback.
    const auto clear_sp = main_sp - 72;
    auto clear = [&](uint64_t ret, uint64_t offset) {
        calls.push_back({Service::fill, service_base + 2, bias + ret, clear_sp, bias + 0x2272580 + offset, 0, 424});
        calls.back().callers = PlatformCall::Callers{clear_sp + 0x18, clear_sp + 0x38,
                                                    bias + 0x100d15, bias + 0x19013};
    };
    clear(0x136a, 0xb01680);
    clear(0x1388, 0xb01828);
    clear(0x13a6, 0xb019d4);
}
}
