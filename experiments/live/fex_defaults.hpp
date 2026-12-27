#pragma once

#include "cpu_launch.hpp"
#include "../../src/cpu/fex_goal30.hpp"
#include <string_view>

namespace ps5::runtime::live_profile {

template<class Get>
bool automatic_fex_enabled(bool capable, Get get) {
    const auto* value = get("PS5_FEX_AUTO");
    return capable && (!value || std::string_view(value) != "0");
}

template<class Get>
CpuCapabilities cpu_capabilities(Get get) {
    auto compatible = [&](const char* name, std::string_view expected) {
        const auto* value = get(name);
        return !value || expected == value;
    };
    const bool checked = cpu::fexcore_primary_available();
    const auto* plan = get("PS5_FEX_CHECKED_PLAN");
    const auto* invert = get("PS5_FEX_EXPERIMENT_INVERT");
    const bool generated = cpu::generated_arm_available(plan && *plan) &&
        compatible("PS5_FEX_TRAIN_EDGES", "0") && compatible("PS5_FEX_N0", "0") &&
        (!invert || !*invert || std::string_view(invert) == "0");
    const bool primary = compatible("PS5_FEX_CONTINUOUS", "1") && compatible("PS5_FEX_PRIMARY", "1") &&
                         compatible("PS5_FEX_COVERAGE", "0");
    const bool native_ok = compatible("PS5_EXPERIMENT_ARM_NATIVE", "0") ||
                           (generated && compatible("PS5_EXPERIMENT_ARM_NATIVE", "1"));
    return {cpu::fexcore_available(), checked, automatic_fex_enabled(checked, get),
            primary && native_ok, primary && generated && !get("PS5_EXPERIMENT_ARM_NATIVE")};
}

// Resolve primary launch once before any JIT policy is cached.
// The CPU library and standalone reference tests keep their own defaults.
template<class Get, class Enable>
bool configure_primary_fex(const CpuPlan& launch, Get get, Enable enable) {
    auto is = [&](const char* name, std::string_view value) {
        const auto* current = get(name);
        return current && value == current;
    };
    if (launch.primary_defaults) {
        if (!get("PS5_FEX_CONTINUOUS") && !enable("PS5_FEX_CONTINUOUS")) return false;
        if (is("PS5_FEX_CONTINUOUS", "1") && !is("PS5_FEX_COVERAGE", "1") &&
            !get("PS5_FEX_PRIMARY") && !enable("PS5_FEX_PRIMARY")) return false;
    }
    if (launch.backend != Backend::fex || !is("PS5_FEX_CONTINUOUS", "1") ||
        !is("PS5_FEX_PRIMARY", "1") || is("PS5_FEX_COVERAGE", "1") ||
        is("PS5_FEX_PRIMARY_DEFAULTS", "0"))
        return true;

    if (launch.native_first && !get("PS5_EXPERIMENT_ARM_NATIVE") &&
        !enable("PS5_EXPERIMENT_ARM_NATIVE")) return false;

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
