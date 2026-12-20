#pragma once

#include "compiled_artifact.hpp"
#include "realtime_shader_key.hpp"

#include <filesystem>

namespace ps5::gpu {

// Only ENOENT permits a cold start. In particular, filesystem::exists
// also returns false for a dangling index link or a non-directory parent.
inline bool realtime_shader_index_missing(const std::filesystem::path& directory) {
    std::error_code error;
    const auto index = std::filesystem::symlink_status(directory / "index.json", error);
    if (index.type() != std::filesystem::file_type::not_found ||
        error != std::errc::no_such_file_or_directory) return false;
    return !std::filesystem::is_symlink(directory) || std::filesystem::is_directory(directory);
}

// Experimental cache of validated offline shader translations. A lookup uses
// the current draw's compiler inputs and fails if its variant is absent.
class RealtimeShaderCache {
    struct State;
    std::unique_ptr<State> state;

public:
    enum class Bootstrap { require_index, on_demand };
    explicit RealtimeShaderCache(const std::filesystem::path& directory,
                                 Bootstrap = Bootstrap::require_index, bool optimized = false);
    ~RealtimeShaderCache();
    void remember(const SubmissionCapture&, const CommandEvent&, const OrderedReplayArtifact&);
    class Frame {
        const RealtimeShaderCache& cache;
        const SubmissionCapture& capture;
        std::vector<Snapshot> snapshots;
        RealtimeShaderKeys keys;

    public:
        Frame(const RealtimeShaderCache&, const SubmissionCapture&);
        OrderedReplayArtifact bind(const CommandEvent&);
        OrderedReplayArtifact bind_for_replay(const CommandEvent&);
    };
};

} // namespace ps5::gpu
