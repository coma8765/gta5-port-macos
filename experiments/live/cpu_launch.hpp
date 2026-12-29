#pragma once
#include "runtime/cpu_backend.hpp"
#include <optional>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
enum class CpuRequest { automatic, native_arm64, unicorn, batches, plain, native_blocks, rosetta, fex, fex_aot };

inline std::optional<CpuRequest> cpu_selector(std::string_view flag) {
    if (flag == "--native-arm64") return CpuRequest::native_arm64;
    if (flag == "--unicorn") return CpuRequest::unicorn;
    if (flag == "--experimental-fexcore") return CpuRequest::fex;
    if (flag == "--experimental-fexcore-aot") return CpuRequest::fex_aot;
    if (flag == "--experimental-rosetta") return CpuRequest::rosetta;
    if (flag == "--experimental-arm64-batching") return CpuRequest::batches;
    if (flag == "--unset-experimental-arm64-batching") return CpuRequest::plain;
    if (flag == "--experimental-native-blocks") return CpuRequest::native_blocks;
    return {};
}

enum class ArmRuntime { none, required, unavailable };

struct CpuCapabilities {
    bool fex{}, checked{}, automatic{}, primary_compatible{true};
    ArmRuntime arm_runtime{};
    bool checked_archives{};
};

struct CpuRequirements {
    Backend unicorn_default{Backend::batches};
    bool checked_primary_only{}, checkpoints{};
    bool rosetta_supported{true};
};

// The correctness-only controls cover plain Unicorn, its ARM64 accelerators
// and checked primary FEX. The helper and AOT stay on full qualification.
inline CpuRequirements scoped_requirements(bool checkpoints) {
    return {.unicorn_default = Backend::unicorn, .checked_primary_only = true,
            .checkpoints = checkpoints, .rosetta_supported = false};
}

struct CpuPlan {
    Backend backend{Backend::unicorn};
    bool primary_defaults{};
    ArmRuntime arm_runtime{};
};

inline CpuPlan select_cpu(CpuRequest request, CpuCapabilities caps, CpuRequirements needs) {
    using enum CpuRequest;
    if (needs.checkpoints) {
        // Never change the backend of an existing automatic archive.
        if (request == fex && needs.checked_primary_only && caps.arm_runtime == ArmRuntime::none &&
            caps.checked_archives && caps.checked && caps.fex && caps.primary_compatible)
            return {Backend::fex,true};
        if (request != automatic && request != unicorn && request != plain)
            throw std::invalid_argument("checkpoint_requires_unicorn");
        return {};
    }
    // Generated programs have one execution path. Checkpoints above
    // require a separate Unicorn state format and never run this path.
    if (caps.arm_runtime != ArmRuntime::none) {
        if (caps.arm_runtime == ArmRuntime::unavailable || !caps.fex || !caps.checked)
            throw std::invalid_argument("arm_runtime_unavailable");
        if (request != automatic && request != native_arm64 && request != fex)
            throw std::invalid_argument("arm_runtime_requires_native");
        return {Backend::fex, true, ArmRuntime::required};
    }
    switch (request) {
    case native_arm64: throw std::invalid_argument("arm_runtime_unavailable");
    case automatic:
        if (caps.automatic && caps.checked && caps.fex && (!needs.checked_primary_only || caps.primary_compatible))
            return {Backend::fex, true};
        [[fallthrough]];
    case unicorn:
        return {needs.unicorn_default};
    case plain: return {};
    case batches: return {Backend::batches};
    case native_blocks: return {Backend::native_blocks};
    case rosetta:
        if (!needs.rosetta_supported) throw std::invalid_argument("scoped_rosetta_unsupported");
        return {Backend::rosetta};
    case fex_aot:
        if (needs.checked_primary_only) throw std::invalid_argument("scoped_fex_aot_unsupported");
        [[fallthrough]];
    case fex:
        if (needs.checked_primary_only && (!caps.checked || !caps.fex))
            throw std::invalid_argument("checked_fexcore_unavailable");
        if (!caps.fex) throw std::invalid_argument("fexcore_unavailable");
        if (needs.checked_primary_only && !caps.primary_compatible)
            throw std::invalid_argument("scoped_fex_configuration");
        if (request == fex_aot) return {Backend::fex_aot};
        return {Backend::fex, needs.checked_primary_only};
    }
}
}
