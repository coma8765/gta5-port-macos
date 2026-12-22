#pragma once

#include "realtime_shader_cache_entries.hpp"
#include "realtime_shader_key.hpp"

#include <filesystem>
#include <functional>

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

// Thread-safe, bounded reuse of immutable imports from the persistent
// store. Live packet validation and exact-key admission still run separately.
struct VerifiedShaderPack {
    struct Draw {
        std::string key;
        CommandEvent draw;
        OrderedReplayArtifact artifact;
    };
    SubmissionCapture capture;
    std::vector<Draw> draws;
};

class VerifiedShaderPacks {
    struct State;
    std::unique_ptr<State> state;
public:
    VerifiedShaderPacks();
    ~VerifiedShaderPacks();
    std::shared_ptr<const VerifiedShaderPack> restore(const std::filesystem::path& directory,
                                                       const std::string& pack_digest);
};

// Experimental cache of validated offline shader translations. A lookup uses
// the current draw's compiler inputs and fails if its variant is absent.
class RealtimeShaderCache {
    struct State;
    std::unique_ptr<State> state;
    bool admit(const SubmissionCapture&, const CommandEvent&, const OrderedReplayArtifact&, bool persisted,
               const std::string& pack_digest = {});

public:
    using Capacity = RealtimeShaderCacheEntries::Capacity;
    enum class Bootstrap { require_index, on_demand };
    explicit RealtimeShaderCache(const std::filesystem::path& directory,
                                 Bootstrap = Bootstrap::require_index, bool optimized = false,
                                 Capacity = Capacity::standard,
                                 std::function<void(bool)> loading = {}, bool reuse_ranges = false);
    uint64_t range_hits() const;
    bool has_spare_capacity() const;
    ~RealtimeShaderCache();
    void remember(const SubmissionCapture&, const CommandEvent&, const OrderedReplayArtifact&);
    // Retained packs are exact-only and never shadow configured seed keys.
    bool remember_persisted(const SubmissionCapture&, const CommandEvent&, const OrderedReplayArtifact&,
                             const std::string& pack_digest = {});
    bool restore_alias(const SubmissionCapture&, const CommandEvent&, const std::string& source,
                       const std::string& pack_digest);
    class Frame {
        const RealtimeShaderCache& cache;
        const SubmissionCapture& capture;
        std::vector<Snapshot> snapshots;
        RealtimeShaderKeys keys;
        std::pair<std::string, std::string> alias;

    public:
        Frame(const RealtimeShaderCache&, const SubmissionCapture&);
        const auto& last_range_hit() const { return alias; }
        OrderedReplayArtifact bind(const CommandEvent&);
        OrderedReplayArtifact bind_for_replay(const CommandEvent&);
    };
};

} // namespace ps5::gpu
