#pragma once

#include "cpu_launch.hpp"
#include <algorithm>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
// Manual request directories use the original full-frame handoff. A window
// with just a library can still validate and preload its prepared index.
inline bool shader_preparation(bool optimized, bool exporter, bool library_only_window,
                               std::optional<bool> choice) {
    const bool supported = optimized && (exporter || library_only_window);
    if (choice.value_or(false) && !supported)
        throw std::invalid_argument("unsupported_shader_preparation");
    return choice.value_or(supported);
}

struct GpuLaunch {
    bool realtime{};
    bool legacy{};
    CpuPlan cpu;
    int first_option{3};
    std::filesystem::path library;
};

// Preserve the capture, verification and shared-memory protocols. They own
// their own submission callbacks and cannot share the real-time consumer.
inline GpuLaunch gpu_launch(int argc, const char* const* argv, const std::filesystem::path& build) {
    if (argc < 3 || std::string_view(argv[2]) != "--execute-launch") return {};
    const std::string_view first = argc > 3 ? argv[3] : "";
    if (first == "--legacy-gpu-support") return {.legacy = true};
    if (first == "--dynamic-agc" || first == "--capture-submission" || first == "--runtime-stdin")
        return {};
    if (first == "--experimental-realtime" || first == "--shader-library") {
        if (argc < 5 || !*argv[4] || std::string_view(argv[4]).starts_with("--"))
            throw std::invalid_argument("realtime_shader_library_required");
        return {.realtime = true, .first_option = 5, .library = argv[4]};
    }
    return {.realtime = true, .library = build.parent_path() / "optimized"};
}

// The CPU selector precedes the GPU mode, including the legacy and stepped protocols.
inline GpuLaunch select_launch(int& argc, char** argv, const std::filesystem::path& build,
                               CpuCapabilities caps = {}) {
    const bool execute = argc > 2 && std::string_view(argv[2]) == "--execute-launch";
    const auto request = argc > 3 ? cpu_selector(argv[3]) : std::nullopt;
    if (request) {
        if (*request == CpuRequest::native_arm64)
            throw std::invalid_argument("native_arm64_requires_scoped_session");
        if (!execute && *request == CpuRequest::unicorn)
            throw std::invalid_argument("unicorn_requires_execute_launch");
        if (!execute && (*request == CpuRequest::fex || *request == CpuRequest::fex_aot))
            throw std::invalid_argument("fexcore_requires_execute_launch");
        if (!execute)
            throw std::invalid_argument(*request == CpuRequest::rosetta
                ? "rosetta_requires_execute_launch" : "arm64_batches_require_execute_launch");
        if (argc > 4 && cpu_selector(argv[4]))
            throw std::invalid_argument("multiple_cpu_selectors");
        std::move(argv + 4, argv + argc + 1, argv + 3);
        --argc;
    }
    auto launch = gpu_launch(argc, argv, build);
    if (execute)
        launch.cpu = select_cpu(request.value_or(CpuRequest::automatic), caps,
            {.unicorn_default = launch.realtime ? Backend::native_blocks : Backend::batches});
    return launch;
}
}
