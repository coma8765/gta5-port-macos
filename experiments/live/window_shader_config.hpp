#pragma once

#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <unistd.h>

namespace ps5::runtime::live_profile {

// Only the host may opt into executing an exporter. Keep the existing
// library-only path when the configured toolchain is incomplete.
inline std::filesystem::path automatic_window_exporter(
        bool automatic, bool windowed, bool checkpoint, bool explicit_library,
        const char* exporter, const char* metal_bin) {
    namespace fs = std::filesystem;
    if (!automatic || !windowed || checkpoint || explicit_library || !exporter) return {};
    const fs::path root(exporter);
    if (!root.is_absolute()) return {};
    fs::path metal;
    if (metal_bin && *metal_bin) {
        metal = metal_bin;
        if (!metal.is_absolute()) return {};
    } else {
        const auto tools = root / "apple-toolchain/mounted/Metal.xctoolchain/usr/metal";
        std::error_code ec;
        metal = fs::is_directory(tools / "current/bin", ec) ? tools / "current/bin" : tools / "32023/bin";
    }

    auto available = [](const fs::path& path, int mode) {
        std::error_code ec;
        return fs::is_regular_file(path, ec) && ::access(path.c_str(), mode) == 0;
    };
    for (auto file : {"inspect_continuation_export.py", "prepare_live_shader_handoff.py",
                      "regenerate_frame_pack.sh", "runs/genuine-restored/frame.ps5s",
                      "runs/genuine-restored/export/frame.json"})
        if (!available(root / file, R_OK)) return {};
    for (auto file : {"compiler-x86-build/first_draw", "metal-build/translate_stage",
                      "spirv-tools-build/tools/spirv-val", "spirv-tools-build/tools/spirv-as",
                      "spirv-tools-build/tools/spirv-dis"})
        if (!available(root / file, X_OK)) return {};
    for (auto file : {"metal", "metallib", "metal-nm", "air-validate"})
        if (!available(metal / file, X_OK)) return {};
    return root;
}

inline std::filesystem::path create_window_shader_requests(const std::filesystem::path& build) {
    auto directory = (build / ".shader-requests.XXXXXX").string();
    if (!build.is_absolute() || !::mkdtemp(directory.data()))
        throw std::runtime_error("realtime_shader_request_directory_create_failed");
    return directory;
}

}
