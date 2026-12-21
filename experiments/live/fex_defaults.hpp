#pragma once

#include "gpu_launch.hpp"
#include "../../src/cpu/fex_goal30.hpp"
#include <string_view>

namespace ps5::runtime::live_profile {

template<class Get>
bool automatic_fex_enabled(bool capable, Get get) {
    const auto* value = get("PS5_FEX_AUTO");
    return capable && (!value || std::string_view(value) != "0");
}

// Resolve primary launch once before any JIT policy is cached.
// The CPU library and standalone reference tests keep their own defaults.
template<class Get, class Enable>
bool configure_primary_fex(const GpuLaunch& launch, Get get, Enable enable) {
    auto is = [&](const char* name, std::string_view value) {
        const auto* current = get(name);
        return current && value == current;
    };
    if (launch.automatic_fex) {
        if (!get("PS5_FEX_CONTINUOUS") && !enable("PS5_FEX_CONTINUOUS")) return false;
        if (is("PS5_FEX_CONTINUOUS", "1") && !is("PS5_FEX_COVERAGE", "1") &&
            !get("PS5_FEX_PRIMARY") && !enable("PS5_FEX_PRIMARY")) return false;
    }
    if (!launch.fexcore || launch.fexcore_aot || !is("PS5_FEX_CONTINUOUS", "1") ||
        !is("PS5_FEX_PRIMARY", "1") || is("PS5_FEX_COVERAGE", "1") ||
        is("PS5_FEX_PRIMARY_DEFAULTS", "0"))
        return true;

    if (is("PS5_FEX_GOAL30", "1")) {
        // Admission uses a different representation of the interior cut.
        if (is("PS5_FEX_ADMIT", "1")) return false;
        for (const char* name : cpu::goal30_options)
            if (!get(name) && !enable(name)) return false;
    }

    for (const char* name : {"PS5_FEX_MULTIBLOCK", "PS5_FEX_PREFIX_POLLS",
                             "PS5_FEX_FAST_GUARDS", "PS5_FEX_BUDGETREG", "PS5_FEX_RANGE_REUSE",
                             "PS5_FEX_ALIGN_LOADS", "PS5_FEX_ALIGN_STORES", "PS5_FEX_LINK_REGIONS",
                             "PS5_FEX_VECTOR_HINTS", "PS5_FEX_DIRTY_GPRS",
                             "PS5_FEX_FP_HELPER", "PS5_FEX_JUMPMEM"}) {
        if (!get(name) && !enable(name)) return false;
    }
    return true;
}

}
