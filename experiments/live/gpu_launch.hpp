#pragma once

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
}
