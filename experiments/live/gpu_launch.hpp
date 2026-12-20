#pragma once

#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
struct GpuLaunch {
    bool realtime{};
    bool legacy{};
    bool rosetta{};
    bool arm64_batches{};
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
inline GpuLaunch select_launch(int& argc, char** argv, const std::filesystem::path& build) {
    const bool rosetta = argc > 3 && std::string_view(argv[3]) == "--experimental-rosetta";
    const bool arm64_batches = argc > 3 && std::string_view(argv[3]) == "--experimental-arm64-batching";
    if (rosetta || arm64_batches) {
        if (std::string_view(argv[2]) != "--execute-launch")
            throw std::invalid_argument(rosetta ? "rosetta_requires_execute_launch" :
                                                   "arm64_batches_require_execute_launch");
        if (argc > 4 && (std::string_view(argv[4]) == "--experimental-arm64-batching" ||
                         std::string_view(argv[4]) == "--experimental-rosetta"))
            throw std::invalid_argument("multiple_cpu_selectors");
        std::move(argv + 4, argv + argc + 1, argv + 3);
        --argc;
    }
    auto launch = gpu_launch(argc, argv, build);
    launch.rosetta = rosetta;
    launch.arm64_batches = arm64_batches;
    return launch;
}
}
