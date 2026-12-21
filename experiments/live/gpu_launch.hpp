#pragma once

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
    bool fexcore{};
    bool fexcore_aot{};
    bool automatic_fex{};
    bool rosetta{};
    bool arm64_batches{};
    bool native_blocks{};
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
                               bool automatic_fex = false) {
    auto fexcore = [](std::string_view arg) {
        return arg == "--experimental-fexcore" || arg == "--experimental-fexcore-aot";
    };
    auto selector = [fexcore](std::string_view arg) {
        return arg == "--unicorn" || fexcore(arg) || arg == "--experimental-rosetta" ||
               arg == "--experimental-arm64-batching" ||
               arg == "--unset-experimental-arm64-batching" || arg == "--experimental-native-blocks";
    };
    const bool execute = argc > 2 && std::string_view(argv[2]) == "--execute-launch";
    const std::string_view cpu = argc > 3 ? argv[3] : "";
    if (selector(cpu)) {
        if (!execute && cpu == "--unicorn")
            throw std::invalid_argument("unicorn_requires_execute_launch");
        if (!execute && fexcore(cpu))
            throw std::invalid_argument("fexcore_requires_execute_launch");
        if (!execute)
            throw std::invalid_argument(cpu == "--experimental-rosetta"
                ? "rosetta_requires_execute_launch" : "arm64_batches_require_execute_launch");
        if (argc > 4 && selector(argv[4]))
            throw std::invalid_argument("multiple_cpu_selectors");
        std::move(argv + 4, argv + argc + 1, argv + 3);
        --argc;
    }
    auto launch = gpu_launch(argc, argv, build);
    launch.automatic_fex = execute && automatic_fex && !selector(cpu);
    launch.fexcore = launch.automatic_fex || fexcore(cpu);
    launch.fexcore_aot = cpu == "--experimental-fexcore-aot";
    launch.rosetta = cpu == "--experimental-rosetta";
    launch.native_blocks = cpu == "--experimental-native-blocks" ||
                           (launch.realtime && !launch.fexcore && (!selector(cpu) || cpu == "--unicorn"));
    launch.arm64_batches = execute && !launch.fexcore && !launch.rosetta &&
                           cpu != "--unset-experimental-arm64-batching";
    return launch;
}
}
