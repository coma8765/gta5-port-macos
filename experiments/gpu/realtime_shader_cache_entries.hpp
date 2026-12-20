#pragma once

#include "compiled_artifact.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>

namespace ps5::gpu {

// Owned by the render thread. Startup keys are pinned (last_use == 0).
class RealtimeShaderCacheEntries {
    struct Entry {
        OrderedReplayArtifact artifact;
        uint64_t last_use;
    };
    std::unordered_map<std::string, Entry> entries;
    uint64_t clock = 0;
    const size_t capacity_;

public:
    static constexpr size_t limit = 1024;
    enum class Capacity { standard, extended };

    explicit RealtimeShaderCacheEntries(Capacity capacity = Capacity::standard)
        : capacity_(capacity == Capacity::extended ? 4096 : limit) {}

    size_t capacity() const { return capacity_; }
    size_t size() const { return entries.size(); }

    bool seed(const std::string& key, OrderedReplayArtifact&& artifact) {
        return size() < capacity() && entries.try_emplace(key, Entry{std::move(artifact), 0}).second;
    }

    const OrderedReplayArtifact* lookup(const std::string& key) {
        const auto it = entries.find(key);
        if (it == entries.end()) return nullptr;
        if (it->second.last_use) it->second.last_use = ++clock;
        return &it->second.artifact;
    }

    void remember(std::string key, const OrderedReplayArtifact& artifact) {
        if (lookup(key)) return;
        if (size() == capacity()) {
            // Scan only on cold admission. A hit needs no extra allocation.
            auto oldest = entries.end();
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if (it->second.last_use &&
                    (oldest == entries.end() || it->second.last_use < oldest->second.last_use))
                    oldest = it;
            }
            if (oldest == entries.end()) return;
            entries.erase(oldest);
        }
        entries.try_emplace(std::move(key), Entry{artifact, ++clock});
    }
};
} // namespace ps5::gpu
