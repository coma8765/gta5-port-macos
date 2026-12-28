#pragma once

#include "cpu_launch.hpp"
#include "../../src/cpu/fex_goal30.hpp"
#include "../../src/cpu/native_session.hpp"
#include <string_view>

namespace ps5::runtime::live_profile {

template<class Get>
bool automatic_fex_enabled(bool capable, Get get) {
    const auto* value = get("PS5_FEX_AUTO");
    return capable && (!value || std::string_view(value) != "0");
}

// Instrumented and fixture headers may omit the owner graphs. They still
// use the same positive launch settings as the production program.
constexpr ArmRuntime generated_runtime(bool combined, bool diagnostic) {
    return combined || diagnostic ? ArmRuntime::required : ArmRuntime::unavailable;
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
    const auto runtime = primary && generated
        ? generated_runtime(cpu::arm_runtime_available(), cpu::arm_diagnostic_build())
        : ArmRuntime::none;
    // A bad override must reach validation even on scoped automatic launches,
    // where an incompatible primary would otherwise select Unicorn.
    const bool native_ok = runtime != ArmRuntime::none || compatible("PS5_EXPERIMENT_ARM_NATIVE", "0");
    return {cpu::fexcore_available(), checked, automatic_fex_enabled(checked, get),
            primary && native_ok, primary && generated && !get("PS5_EXPERIMENT_ARM_NATIVE"), runtime};
}

struct ArmSetting {
    const char* name;
    const char* value;
    bool supply{true};
    const char* diagnostic{};
};

inline constexpr ArmSetting arm_settings[]{
    // Primary defaults supply NATIVE. PRIMARY_DEFAULTS and DATA_OFFSETS
    // already default to enabled with the runtime.
    {"PS5_EXPERIMENT_ARM_NATIVE", "1", false},
    {"PS5_FEX_PRIMARY_DEFAULTS", "1", false},
    {"PS5_EXPERIMENT_ARM_DATA_OFFSETS", "1", false},
    {"PS5_EXPERIMENT_ARM_RUNTIME", "1"},
    {"PS5_EXPERIMENT_ARM_CLOCKLESS", "all"},
    {"PS5_EXPERIMENT_ARM_HOST_SPANS", "pages"},
    {"PS5_EXPERIMENT_ARM_WORKER_FENCES", "1"},
    {"PS5_EXPERIMENT_ARM_SHARE_INPUTS", "1"},
    {"PS5_EXPERIMENT_ARM_SMEM_SCRATCH", "1"},
    {"PS5_FEX_LAZY_STATE", "1"},
    {"PS5_EXPERIMENT_ARM_SERVICE_RESUME", "1", true, "verify"},
};

template<class Get>
const ArmSetting* arm_runtime_conflict(const CpuPlan& launch, Get get) {
    if (launch.arm_runtime != ArmRuntime::required) return nullptr;
    for (const auto& option : arm_settings) {
        const auto* value = get(option.name);
        if (value && std::string_view(value) != option.value &&
            (!option.diagnostic || std::string_view(value) != option.diagnostic))
            return &option;
    }
    return nullptr;
}

template<class Get, class Set>
bool configure_arm_runtime(const CpuPlan& launch, Get get, Set set) {
    if (launch.arm_runtime == ArmRuntime::none) return true;
    for (const auto& option : arm_settings)
        if (option.supply && !get(option.name) && !set(option.name, option.value)) return false;
    return true;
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
