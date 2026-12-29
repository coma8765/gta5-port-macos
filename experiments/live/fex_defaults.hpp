#pragma once

#include "cpu_launch.hpp"
#include "launch_timing.hpp"
#include "../../src/cpu/fex_goal30.hpp"
#include "../../src/cpu/native_session.hpp"
#include <cstdio>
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

// A linked dispatcher can decline the loaded text. Require its bounded
// admission before the first dispatch, independently of deadline policy.
inline void require_static_owner(const cpu::Engine& engine, bool prepared) {
    if (!prepared || !cpu::arm_runtime_available() || !cpu::arm_session_active(engine) ||
        engine.began_execution())
        throw std::runtime_error("arm_program_not_admitted");
    launch_timing.accept();
    std::fprintf(stderr, "ARM_STATIC_OWNER admitted=1\n");
}

template<class Get>
CpuCapabilities cpu_capabilities(Get get) {
    auto compatible = [&](const char* name, std::string_view expected) {
        const auto* value = get(name);
        return !value || expected == value;
    };
    const bool checked = cpu::fexcore_primary_available();
    // Presence is a property of the linked program. Environment conflicts
    // are reported on the selected plan, never used to change the backend.
    if (cpu::arm_program_present())
        return {cpu::fexcore_available(), checked, true, true,
                generated_runtime(cpu::arm_runtime_available(),
                                  cpu::arm_diagnostic_build() && cpu::generated_arm_available(true))};
    const bool primary = compatible("PS5_FEX_CONTINUOUS", "1") && compatible("PS5_FEX_PRIMARY", "1") &&
                         compatible("PS5_FEX_COVERAGE", "0");
    const bool archives = cpu::fexcore_checkpoint_available() && compatible("PS5_EXPERIMENT_ARM_COLD","0") &&
                          compatible("PS5_FEX_EXPERIMENT_INVERT","0") && compatible("PS5_FEX_TRAIN_EDGES","0");
    return {cpu::fexcore_available(), checked, automatic_fex_enabled(checked, get), primary, {}, archives};
}

struct ArmSetting {
    const char* name;
    const char* value;
    bool supply{true};
    const char* diagnostic{};
};

inline constexpr ArmSetting arm_settings[]{
    {"PS5_FEX_AUTO", "1", false},
    {"PS5_FEX_PRIMARY", "1", false},
    {"PS5_FEX_CONTINUOUS", "1", false},
    {"PS5_FEX_BANKS", "1", false},
    {"PS5_FEX_GPU_PAGES", "1", false},
    {"PS5_FEX_COVERAGE", "0", false},
    {"PS5_FEX_TRAIN_EDGES", "0", false},
    {"PS5_FEX_N0", "0", false},
    {"PS5_FEX_EXPERIMENT_INVERT", "0", false},
    {"PS5_FEX_PRIMARY_DEFAULTS", "1", false},
    {"PS5_EXPERIMENT_ARM_DATA_OFFSETS", "1", false},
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
