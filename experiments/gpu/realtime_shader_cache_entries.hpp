#pragma once

#include "compiled_artifact.hpp"

#include <cstdint>
#include <string>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace ps5::gpu {

// Owned by the render thread. Startup keys are pinned (last_use == 0).
class RealtimeShaderCacheEntries {
public:
    enum class Source { prepared, memory, restored };

private:
    struct Entry {
        OrderedReplayArtifact artifact;
        uint64_t last_use;
        Source source;
        // Set only after validating a retained range-compatible pack. This
        // is never inserted into families and disappears on normal eviction.
        std::string persisted_family{}, pack_digest{};
    };
    std::unordered_map<std::string, Entry> entries;
    // Secondary entries retain no code. An evicted exact entry cannot be
    // resurrected by a family lookup and cannot reserve capacity.
    std::unordered_map<std::string, std::string> families;
    size_t reserved_{};
    uint64_t clock = 0;
    const size_t capacity_;

public:
    static constexpr size_t limit = 1024;
    enum class Capacity { standard, extended };

    explicit RealtimeShaderCacheEntries(Capacity capacity = Capacity::standard)
        : capacity_(capacity == Capacity::extended ? 4096 : limit) {}

    size_t capacity() const { return capacity_; }
    size_t size() const { return entries.size(); }
    bool has_spare_capacity() const { return size() + reserved_ < capacity(); }

    // Index keys are pinned before their source packs are read. Dynamic
    // entries may only use the remainder of the configured budget.
    void reserve_seeds(size_t count) {
        if (size() || reserved_ || count > capacity()) throw std::logic_error("invalid seed reservation");
        reserved_ = count;
    }

    void release_seeds(size_t count) {
        if (count > reserved_) throw std::logic_error("invalid seed release");
        reserved_ -= count;
    }

    bool seed(const std::string& key, OrderedReplayArtifact&& artifact) {
        if (size() == capacity() || !entries.try_emplace(key, Entry{std::move(artifact), 0, Source::prepared}).second)
            return false;
        if (reserved_) --reserved_;
        return true;
    }

    const OrderedReplayArtifact* lookup(const std::string& key, Source* source = nullptr) {
        const auto it = entries.find(key);
        if (it == entries.end()) return nullptr;
        if (it->second.last_use) it->second.last_use = ++clock;
        if (source) *source = it->second.source;
        return &it->second.artifact;
    }

    void index_range(const std::string& family, const std::string& key) {
        if (family.empty()) return;
        const auto it = entries.find(key);
        if (it == entries.end()) return;
        const auto& artifact = it->second.artifact;
        if (!artifact.accepts_range(artifact.draw.first_vertex, artifact.draw.vertex_count)) return;
        // Retain the lowest safe legacy offset per phase. Ordinary families
        // have fixed-length digests, distinct from the tagged phase keys.
        auto slot = family;
        if (artifact.basis_offset) {
            slot.push_back(static_cast<char>(*artifact.basis_offset % 3));
            auto current = families.find(slot);
            if (current != families.end() &&
                entries.at(current->second).artifact.basis_offset <= artifact.basis_offset) return;
        }
        families.insert_or_assign(std::move(slot), key);
    }

    const OrderedReplayArtifact* lookup_range(const std::string& family, Word first = 0, Word count = 0,
                                               std::string* source_key = nullptr, Source* source = nullptr) {
        auto it = families.find(family);
        if (it == families.end()) it = families.find(family + static_cast<char>(first % 3));
        if (it == families.end() || !entries.at(it->second).artifact.accepts_range(first, count)) return nullptr;
        if (source_key) *source_key = it->second;
        return lookup(it->second, source);
    }

    void retain_provenance(const std::string& key, std::string family, std::string digest) {
        auto it = entries.find(key);
        if (it == entries.end() || !it->second.last_use) return;
        it->second.persisted_family = std::move(family);
        it->second.pack_digest = std::move(digest);
    }

    const OrderedReplayArtifact* retained(const std::string& source, const std::string& family,
                                          const std::string& digest) {
        const auto it = entries.find(source);
        if (it == entries.end() || family.empty() || digest.empty() ||
            it->second.persisted_family != family || it->second.pack_digest != digest) return nullptr;
        return lookup(source);
    }

    void remember(std::string key, const OrderedReplayArtifact& artifact, Source source = Source::memory) {
        if (lookup(key)) return;
        if (size() + reserved_ == capacity()) {
            // Scan only on cold admission. A hit needs no extra allocation.
            auto oldest = entries.end();
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if (it->second.last_use &&
                    (oldest == entries.end() || it->second.last_use < oldest->second.last_use))
                    oldest = it;
            }
            if (oldest == entries.end()) return;
            std::erase_if(families, [&](const auto& item) { return item.second == oldest->first; });
            entries.erase(oldest);
        }
        entries.try_emplace(std::move(key), Entry{artifact, ++clock, source});
    }
};
} // namespace ps5::gpu
