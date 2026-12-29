#pragma once

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace ps5::runtime::live_profile {

struct WindowShaderTools {
    std::filesystem::path root, metal, worker, python;
    std::string error;
};

// The build selects the Python entry point independently of the binary
// installation. Never search the selected title, request directory or PATH.
inline WindowShaderTools window_shader_tools(
        const std::filesystem::path& root, const char* metal_bin,
        const std::filesystem::path& worker = LIVE_SHADER_WORKER,
        const std::filesystem::path& python = LIVE_PYTHON,
        const std::filesystem::path& game = {}) {
    namespace fs = std::filesystem;
    WindowShaderTools tools{root, {}, worker, python, {}};
    std::error_code ec;
    const auto selected = game.empty() ? fs::path{} : fs::canonical(game, ec);
    if (ec) {
        tools.error = "invalid_shader_game_path";
        return tools;
    }
    auto required = [&](const fs::path& path, const std::string& name, int mode = 0) {
        if (!path.is_absolute() || path.native().find_first_of("\r\n") != std::string::npos)
            tools.error = "invalid_shader_tool_" + name;
        else if (mode ? !fs::is_regular_file(path, ec) || ::access(path.c_str(), mode)
                      : !fs::is_directory(path, ec))
            tools.error = "missing_shader_tool_" + name;
        else if (!selected.empty()) {
            // Neither the configured path nor its symlink target may
            // come from the selected title. Check individual tools too.
            auto in_game = [&](const fs::path& candidate) {
                const auto relative = candidate.lexically_relative(selected);
                return relative.empty() || *relative.begin() != "..";
            };
            if (in_game(path.lexically_normal()) || in_game(fs::canonical(path, ec)) || ec)
                tools.error = "untrusted_shader_tool_" + name;
        }
        return tools.error.empty();
    };
    if (!required(root, "root") || !required(worker, "worker", R_OK) ||
        !required(python, "python", X_OK)) return tools;
    for (const fs::path file : {"compiler-x86-build/first_draw", "metal-build/translate_stage",
                                "spirv-tools-build/tools/spirv-val", "spirv-tools-build/tools/spirv-as",
                                "spirv-tools-build/tools/spirv-dis"})
        if (!required(root / file, file.filename().string(), X_OK)) return tools;
    if (metal_bin && *metal_bin) {
        tools.metal = metal_bin;
    } else {
        const auto metal = root / "apple-toolchain/mounted/Metal.xctoolchain/usr/metal";
        tools.metal = fs::is_directory(metal / "current/bin", ec) ? metal / "current/bin" : metal / "32023/bin";
    }
    if (!required(tools.metal, "metal_bin")) return tools;
    for (auto file : {"metal", "metallib", "metal-nm", "air-validate"})
        if (!required(tools.metal / file, file, X_OK)) return tools;
    return tools;
}

// Preserve library-only operation when a trusted compiler isn't available.
inline std::filesystem::path automatic_window_exporter(
        bool automatic, bool windowed, bool checkpoint, bool explicit_library,
        const char* exporter, const char* metal_bin,
        const std::filesystem::path& game = {},
        const std::filesystem::path& installed = LIVE_SHADER_ROOT) {
    if (!automatic || !windowed || checkpoint || explicit_library) return {};
    auto tools = window_shader_tools(exporter ? std::filesystem::path(exporter) : installed,
                                     metal_bin, LIVE_SHADER_WORKER, LIVE_PYTHON, game);
    if (tools.error.empty()) return tools.root;
    std::fprintf(stderr, "RT_SHADER_COMPILER reason=%s\n", tools.error.c_str());
    return {};
}

// Diagnostic CLI arguments may be relative to the caller. Resolve once,
// then enforce the same tool checks before accepting an explicit override.
inline std::filesystem::path explicit_window_exporter(const std::filesystem::path& exporter,
                                                       const std::filesystem::path& game) {
    const auto tools = window_shader_tools(std::filesystem::absolute(exporter), std::getenv("METAL_BIN_DIR"),
                                           LIVE_SHADER_WORKER, LIVE_PYTHON, game);
    if (!tools.error.empty()) throw std::invalid_argument(tools.error);
    return tools.root;
}

inline std::filesystem::path create_window_shader_requests(const std::filesystem::path& build) {
    auto directory = (build / ".shader-requests.XXXXXX").string();
    if (!build.is_absolute() || !::mkdtemp(directory.data()))
        throw std::runtime_error("realtime_shader_request_directory_create_failed");
    return directory;
}

}
