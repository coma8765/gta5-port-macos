#pragma once

#include "../gpu/realtime_shader_cache.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace ps5::runtime::live_profile {

// The store is an index over retained, trusted export directories. It never
// deserializes machine code on its own. The normal import verifies the pack,
// manifest, capture, stage identities and libraries, then the reducer must
// reproduce the exact key from that capture before publishing a candidate.
class WindowShaderStore {
    using Path = std::filesystem::path;
    using Cache = gpu::RealtimeShaderCache;
    using Keys = std::set<std::string>;
    using Clock = std::chrono::steady_clock;
    static long long micros(Clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    }
    struct Batch {
        std::shared_ptr<const gpu::VerifiedShaderPack> pack;
        std::string record;
        std::vector<size_t> draws;
    };
    Path root;
    gpu::VerifiedShaderPacks packs;
    // Only aliases actually used from this session's fresh exports are written.
    std::map<std::string, std::string> exported;
    Keys written;
    std::mutex mutex;
    std::condition_variable_any changed;
    // Only the current cache owner publishes to the GPU cache. Keep a small
    // lookahead of owned, fully validated captures, never borrowed guest bytes.
    static constexpr size_t lookahead = 4;
    std::deque<std::shared_ptr<Batch>> pending;
    bool complete = false;
    std::string loading;
    std::jthread loader; // joins before the handoff slot and mutex are destroyed

    static std::vector<uint8_t> read(const Path& path, size_t limit) {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        const auto end = file.tellg();
        if (end <= 0 || static_cast<uintmax_t>(end) > limit) throw std::runtime_error("shader_store_size");
        std::vector<uint8_t> bytes(static_cast<size_t>(end));
        file.seekg(0);
        if (!file.read(reinterpret_cast<char*>(bytes.data()), bytes.size()))
            throw std::runtime_error("shader_store_read");
        return bytes;
    }
    static bool valid_key(std::string_view key) {
        return key.size() == 64 && key.find_first_not_of("0123456789abcdef") == key.npos;
    }
    static std::string digest(const Path& path) {
        const auto bytes = read(path, 16u << 20);
        unsigned char hash[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), hash);
        constexpr auto hex = "0123456789abcdef";
        std::string result;
        for (auto value : hash) {
            result += hex[value >> 4];
            result += hex[value & 15];
        }
        return result;
    }
    static std::vector<gpu::Snapshot> snapshots(const gpu::SubmissionCapture& capture) {
        std::vector<gpu::Snapshot> result;
        for (const auto& r : capture.resources) result.push_back({r.address, r.bytes});
        return result;
    }
    static std::string key(const gpu::SubmissionCapture& capture, const gpu::CommandEvent& draw) {
        return gpu::realtime_shader_key(capture, draw, snapshots(capture));
    }
    static std::string marker(const Path& path) {
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path))) return {};
        const auto bytes = read(path, 4161);
        std::string record(bytes.begin(), bytes.end());
        if (record.size() < 67 || !valid_key(record.substr(0, 64)) || record[64] != '\n' ||
            record[65] != '/' || record.find_first_of("\n\r\0", 65, 3) != record.npos) return {};
        return record;
    }
    std::unique_ptr<Batch> load(const std::string& record, Keys wanted) {
        auto batch = std::make_unique<Batch>();
        batch->record = record;
        batch->pack = packs.restore(record.substr(65), record.substr(0, 64));
        if (!batch->pack) return {};
        const auto& draws = batch->pack->draws;
        for (size_t i = 0; i < draws.size(); ++i)
            if (wanted.erase(draws[i].key)) batch->draws.push_back(i);
        // A stale marker cannot veto a verified sibling in the same pack.
        if (batch->draws.empty()) return {};
        return batch;
    }
    static bool admit(Cache& cache, const Batch& batch, size_t index) {
        const auto& item = batch.pack->draws[index];
        return cache.remember_persisted(batch.pack->capture, item.draw, item.artifact,
                                        batch.record.substr(0, 64));
    }
    std::optional<bool> consume(Cache& cache, const std::string& record = {},
                                const std::string& wanted = {}, std::shared_ptr<const Batch>* selected = nullptr) {
        std::unique_lock lock(mutex);
        auto it = pending.begin();
        if (!record.empty()) {
            // The producer reserves a free slot before starting I/O. A
            // demanded import never waits for unrelated cache publication.
            changed.wait(lock, [&] { return loading != record; });
            it = std::find_if(it, pending.end(), [&](const auto& batch) { return batch->record == record; });
        }
        if (it == pending.end()) return std::nullopt;
        auto batch = *it;
        auto& draws = batch->draws;
        if (!wanted.empty()) {
            auto hit = std::find_if(draws.begin(), draws.end(), [&](size_t i) { return batch->pack->draws[i].key == wanted; });
            if (hit == draws.end()) return std::nullopt;
            if (&*hit != &draws.back()) std::iter_swap(hit, draws.end() - 1);
        }
        auto candidate = std::move(draws.back());
        draws.pop_back();
        if (draws.empty()) {
            pending.erase(it);
            changed.notify_one();
        }
        lock.unlock();
        if (selected) *selected = batch;
        return admit(cache, *batch, candidate);
    }
    size_t publish_until(Cache& cache, Clock::time_point deadline, bool wait) {
        const auto start = Clock::now();
        size_t count = 0, examined = 0;
        while (Clock::now() < deadline) {
            if (auto result = consume(cache)) {
                count += *result;
                ++examined;
                continue;
            }
            if (!wait) break;
            std::unique_lock lock(mutex);
            changed.wait_until(lock, deadline, [&] { return complete || !pending.empty(); });
            if (pending.empty()) break;
        }
        if (examined || wait)
            std::fprintf(stderr, "RT_SHADER_PRELOAD %zu startup=%d examined=%zu elapsed_us=%lld\n",
                         count, int(wait), examined, micros(start));
        return count;
    }
    void write_record(const Path& target, const std::string& record) {
        auto tmp = (root / ".publish-XXXXXX").string();
        const int fd = ::mkstemp(tmp.data());
        if (fd == -1) throw std::runtime_error("shader_store_create");
        const auto written = ::write(fd, record.data(), record.size());
        if (::close(fd) || written != static_cast<ssize_t>(record.size()) ||
            ::rename(tmp.c_str(), target.c_str())) {
            ::unlink(tmp.c_str());
            throw std::runtime_error("shader_store_publish");
        }
    }

    bool restore_exact(Cache& cache, const std::string& record, const std::string& wanted,
                       std::shared_ptr<const Batch>* selected = nullptr) {
        if (auto result = consume(cache, record, wanted, selected)) return *result;
        auto batch = load(record, {wanted});
        if (!batch || !admit(cache, *batch, batch->draws.front())) return false;
        if (selected) *selected = std::move(batch);
        return true;
    }

    bool restore_alias(Cache& cache, const gpu::SubmissionCapture& capture, const gpu::CommandEvent& draw,
                       const std::string& wanted) {
        const auto file = root / ("alias-" + wanted);
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(file))) return false;
        const auto bytes = read(file, 194);
        const std::string record(bytes.begin(), bytes.end());
        if (record.size() != 194 || !record.starts_with(wanted + "\n") || record[129] != '\n') return false;
        const auto source = record.substr(65, 64);
        const auto pack = record.substr(130);
        if (!valid_key(source) || !valid_key(pack) || source == wanted) return false;
        const auto origin = marker(root / source);
        if (!origin.starts_with(pack + "\n")) return false;
        if (cache.restore_alias(capture, draw, source, pack)) return true;
        // A foreground lookup may outrun the bounded preloader.
        return restore_exact(cache, origin, source) && cache.restore_alias(capture, draw, source, pack);
    }

    void prepare(std::stop_token stop) {
        struct Group {
            std::filesystem::file_time_type latest = std::filesystem::file_time_type::min();
            Keys keys;
        };
        const auto start = Clock::now();
        std::map<std::string, Group> groups;
        size_t scanned = 0, indexed = 0, skipped = 0;
        for (const auto& item : std::filesystem::directory_iterator(root)) {
            if (stop.stop_requested()) return;
            if (scanned == 65536 || indexed == 4096) break;
            ++scanned;
            const auto name = item.path().filename().string();
            // Alias files can greatly outnumber exact entries. Their source
            // packs are loaded here; each alias still needs a live draw.
            if (!valid_key(name)) continue;
            try {
                auto record = marker(item.path());
                if (record.empty()) { ++skipped; continue; }
                const auto stamp = item.last_write_time();
                auto& group = groups[record];
                group.latest = std::max(group.latest, stamp);
                group.keys.insert(name);
                ++indexed;
            } catch (const std::exception&) { ++skipped; }
        }
        std::vector<decltype(groups)::iterator> order;
        for (auto it = groups.begin(); it != groups.end(); ++it) order.push_back(it);
        std::stable_sort(order.begin(), order.end(), [](auto a, auto b) {
            return a->second.latest > b->second.latest;
        });
        const auto scan_us = micros(start);
        // Reserve half the extended cache for pinned seeds and demand
        // admissions. The cache enforces its own actual capacity as well.
        constexpr size_t max_ready = 2048;
        size_t packs = 0, count = 0;
        long long load_us = 0;
        for (auto it : order) {
            if (stop.stop_requested() || packs == 512 || count >= max_ready) break;
            const auto& record = it->first;
            auto& wanted = it->second.keys;
            while (wanted.size() > max_ready - count) wanted.erase(wanted.begin());
            {
                std::unique_lock lock(mutex);
                if (!changed.wait(lock, stop, [&] { return pending.size() < lookahead; })) break;
                loading = record;
            }
            const auto begin = Clock::now();
            ++packs;
            const auto expected = wanted.size();
            std::unique_ptr<Batch> batch;
            try { batch = load(record, std::move(wanted)); }
            catch (const gpu::Error&) {}
            catch (const std::exception&) {}
            load_us += micros(begin);
            const size_t ready = batch ? batch->draws.size() : 0;
            skipped += expected - ready;
            count += ready;
            {
                std::lock_guard lock(mutex);
                loading.clear();
                if (batch) pending.push_back(std::move(batch));
            }
            changed.notify_all();
        }
        std::fprintf(stderr, "RT_SHADER_WARMUP scanned=%zu indexed=%zu packs=%zu ready=%zu skipped=%zu "
                     "scan_us=%lld import_us=%lld elapsed_us=%lld\n",
                     scanned, indexed, packs, count, skipped, scan_us, load_us, micros(start));
    }
public:
    explicit WindowShaderStore(Path directory) : root(std::move(directory)) {
        if (root.empty()) return;
        struct stat info{};
        if (!root.is_absolute() || (::mkdir(root.c_str(), 0700) && errno != EEXIST) ||
            ::lstat(root.c_str(), &info) || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() ||
            (info.st_mode & 0077))
            throw std::runtime_error("shader_store_requires_private_directory");
    }
    void preload() {
        if (root.empty() || loader.joinable()) return;
        loader = std::jthread([this](std::stop_token stop) {
            try { prepare(stop); }
            catch (const std::exception&) { std::clog << "RT_SHADER_PRELOAD_SKIPPED\n"; }
            {
                std::lock_guard lock(mutex);
                loading.clear();
                complete = true;
            }
            changed.notify_all();
        });
    }
    // Startup on the preparation worker only. Timeouts are soft at the
    // boundary of one checked admission; remaining work continues in drain.
    size_t prewarm(Cache& cache, std::chrono::milliseconds budget = std::chrono::milliseconds(1500)) {
        if (!loader.joinable()) return 0;
        return publish_until(cache, Clock::now() + budget, true);
    }
    size_t drain(Cache& cache) {
        if (!loader.joinable()) return 0;
        return publish_until(cache, Clock::now() + std::chrono::milliseconds(1), false);
    }
    bool restore(Cache& cache, const gpu::SubmissionCapture& capture, const gpu::CommandEvent& draw) {
        if (root.empty()) return false;
        const auto wanted = key(capture, draw);
        try {
            auto record = marker(root / wanted);
            if (record.empty()) return restore_alias(cache, capture, draw, wanted);
            std::shared_ptr<const Batch> selected;
            if (!restore_exact(cache, record, wanted, &selected)) return false;
            const auto& pack = selected->pack;
            const auto pack_digest = record.substr(0, 64);
            // Small projected requests commonly contain several misses in
            // one pack. Admit verified siblings only if their own markers
            // still name this exact pack. Do not displace a live entry or
            // spend reserved seed slots to speculate on future draws.
            const auto& peers = pack->draws;
            if (peers.size() <= 32) for (const auto& peer : peers) {
                if (!cache.has_spare_capacity()) break;
                if (peer.key == wanted) continue;
                try {
                    if (marker(root / peer.key) == record)
                        cache.remember_persisted(pack->capture, peer.draw,
                                                 peer.artifact, pack_digest);
                } catch (const gpu::Error&) { /* keep the requested exact hit */ }
                catch (const std::exception&) { /* independently stale marker */ }
            }
            return true;
        } catch (const gpu::Error&) { return false; }
        catch (const std::exception&) { return false; }
    }
    void remember_alias(const Cache::Frame& frame) {
        if (root.empty() || written.size() >= 4096) return;
        const auto& [target, source] = frame.last_range_hit();
        if (target.empty() || written.contains(target)) return;
        const auto it = exported.find(source);
        if (it == exported.end()) return;
        try {
            write_record(root / ("alias-" + target), target + "\n" + source + "\n" + it->second);
            written.insert(target);
        } catch (const std::exception&) { std::clog << "RT_SHADER_ALIAS_SKIPPED\n"; }
    }
    // All draws in one admission share a verified pack. Hash its manifest
    // once, even when a cold frame introduces many distinct keys.
    void remember_batch(const Path& frame, const gpu::SubmissionCapture& capture,
                        std::span<const gpu::CommandEvent* const> draws) {
        if (root.empty() || draws.empty()) return;
        try {
            const auto dir = std::filesystem::canonical(frame);
            const auto pack = digest(dir / "pack/pack.json");
            const auto record = pack + "\n" + dir.string();
            const auto memory = snapshots(capture);
            gpu::RealtimeShaderKeys keys(capture, memory);
            for (const auto* draw : draws) {
                const auto name = keys.key(*draw);
                write_record(root / name, record);
                if (exported.size() < 4096 || exported.contains(name)) exported[name] = pack;
            }
        } catch (const std::exception&) { std::clog << "RT_SHADER_STORE_SKIPPED\n"; }
    }
    void remember(const Path& frame, const gpu::SubmissionCapture& capture, const gpu::CommandEvent& draw) {
        const auto* entry = &draw;
        remember_batch(frame, capture, {&entry, 1});
    }
};
}
