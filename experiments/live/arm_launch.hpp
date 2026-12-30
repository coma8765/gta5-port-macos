#pragma once

#include "launch_timing.hpp"
#include "cpu/fex_goal30.hpp"
#include "cpu/native_session.hpp"
#include <cstdio>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {

// A linked dispatcher can decline the loaded text. The first-touch compiler
// also has to acquire its session before any checked fallback may run.
inline void require_arm_owner(const cpu::Engine& engine, bool prepared) {
    if (!prepared || !cpu::arm_session_active(engine) || engine.began_execution())
        throw std::runtime_error("arm_program_not_admitted");
    launch_timing.accept();
    std::fprintf(stderr, "%s admitted=1\n", cpu::arm_cold_available() ? "ARM_COLD_OWNER" : "ARM_STATIC_OWNER");
}

struct ArmSetting {
    const char* name;
    const char* value;
    bool supply{true};
    const char* diagnostic{};
};

inline constexpr ArmSetting arm_settings[]{
    {"PS5_FEX_AUTO", "1", false},
    {"PS5_FEX_PRIMARY", "1"},
    {"PS5_FEX_CONTINUOUS", "1"},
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

inline constexpr ArmSetting first_touch{"PS5_EXPERIMENT_ARM_COLD", "1"};

template<class Get>
const ArmSetting* arm_runtime_conflict(bool cold, Get get) {
    // Linked ARM modules can use the same opt-in to resolve a warm module.
    // Only a first-touch build must have it set.
    if (const auto* value = get(first_touch.name); cold && value && std::string_view(value) != first_touch.value)
        return &first_touch;
    for (const auto& option : arm_settings) {
        const auto* value = get(option.name);
        if (value && std::string_view(value) != option.value &&
            (!option.diagnostic || std::string_view(value) != option.diagnostic))
            return &option;
    }
    return nullptr;
}

// Configure the ARM owner and the checked fallback together, before creating
// the engine. Individual fallback optimizations can still be disabled.
template<class Get, class Set>
bool configure_arm_runtime(bool cold, Get get, Set set) {
    auto is = [&](const char* name, std::string_view value) {
        const auto* current = get(name);
        return current && value == current;
    };
    const bool goal30 = is("PS5_FEX_GOAL30", "1");
    if (goal30 && is("PS5_FEX_ADMIT", "1")) return false;
    if (cold && !get(first_touch.name) && !set(first_touch.name, first_touch.value)) return false;
    for (const auto& option : arm_settings)
        if (option.supply && !get(option.name) && !set(option.name, option.value)) return false;
    if (goal30)
        for (const char* name : cpu::goal30_options)
            if (!get(name) && !set(name, "1")) return false;

    for (const char* name : {"PS5_FEX_MULTIBLOCK", "PS5_FEX_PREFIX_POLLS",
                             "PS5_FEX_FAST_GUARDS", "PS5_FEX_BUDGETREG", "PS5_FEX_RANGE_REUSE",
                             "PS5_FEX_ALIGN_LOADS", "PS5_FEX_ALIGN_STORES", "PS5_FEX_LINK_REGIONS",
                             "PS5_FEX_VECTOR_HINTS", "PS5_FEX_DIRTY_GPRS",
                             "PS5_FEX_FP_HELPER", "PS5_FEX_JUMPMEM"}) {
        if (!get(name) && !set(name, "1")) return false;
    }
    return true;
}

}
