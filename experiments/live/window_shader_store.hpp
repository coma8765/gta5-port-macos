#pragma once

#include "../gpu/realtime_shader_cache.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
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
    struct Batch {
        std::shared_ptr<const gpu::VerifiedShaderPack> pack;
        std::string pack_digest;
        std::vector<size_t> indices;
    };
    Path root;
    gpu::VerifiedShaderPacks packs;
    // Only aliases actually used from this session's fresh exports are written.
    std::map<std::string, std::string> exported;
    Keys written;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::unique_ptr<Batch> pending;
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
        batch->pack_digest = record.substr(0, 64);
        batch->pack = packs.restore(record.substr(65), batch->pack_digest);
        if (!batch->pack) return {};
        // An import can contain unrelated draws. Publish only entries whose
        // exact keys are vouched for by this set of persistent markers.
        const auto& draws = batch->pack->draws;
        for (size_t i = 0; i < draws.size() && !wanted.empty(); ++i)
            if (wanted.erase(draws[i].key)) batch->indices.push_back(i);
        if (!wanted.empty()) return {};
        return batch;
    }
    static size_t publish(Cache& cache, const Batch& batch) {
        size_t count = 0;
        for (auto index : batch.indices) {
            const auto& item = batch.pack->draws[index];
            count += cache.remember_persisted(batch.pack->capture, item.draw, item.artifact, batch.pack_digest);
        }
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
        auto batch = load(origin, {source});
        return batch && publish(cache, *batch) == 1 && cache.restore_alias(capture, draw, source, pack);
    }

    void prepare(std::stop_token stop) {
        std::map<std::string, Keys> groups;
        size_t scanned = 0;
        for (const auto& item : std::filesystem::directory_iterator(root)) {
            if (stop.stop_requested() || ++scanned > 4096) break;
            const auto name = item.path().filename().string();
            if (!valid_key(name)) continue;
            try {
                auto record = marker(item.path());
                if (!record.empty()) groups[record].insert(name);
            } catch (const std::exception&) { /* stale record, fall back to live export */ }
        }
        size_t packs = 0, count = 0;
        for (auto& [record, wanted] : groups) {
            if (stop.stop_requested() || ++packs > 128 || (count += wanted.size()) > 448) break;
            std::unique_ptr<Batch> batch;
            try { batch = load(record, std::move(wanted)); }
            catch (const gpu::Error&) { continue; }
            catch (const std::exception&) { continue; }
            if (!batch) continue;
            std::unique_lock lock(mutex);
            if (!changed.wait(lock, stop, [&] { return !pending; })) break;
            pending = std::move(batch);
        }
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
        });
    }
    void drain(Cache& cache) {
        if (root.empty()) return;
        std::unique_ptr<Batch> batch;
        {
            std::lock_guard lock(mutex);
            batch = std::move(pending);
        }
        if (!batch) return;
        changed.notify_one();
        const auto count = publish(cache, *batch);
        std::clog << "RT_SHADER_PRELOAD " << count << '\n';
    }
    bool restore(Cache& cache, const gpu::SubmissionCapture& capture, const gpu::CommandEvent& draw) {
        if (root.empty()) return false;
        const auto wanted = key(capture, draw);
        try {
            auto record = marker(root / wanted);
            if (record.empty()) return restore_alias(cache, capture, draw, wanted);
            auto batch = load(record, {wanted});
            if (!batch || publish(cache, *batch) != 1) return false;
            // Small projected requests commonly contain several misses in
            // one pack. Admit verified siblings only if their own markers
            // still name this exact pack. Do not displace a live entry or
            // spend reserved seed slots to speculate on future draws.
            const auto& peers = batch->pack->draws;
            if (peers.size() <= 32) for (const auto& peer : peers) {
                if (!cache.has_spare_capacity()) break;
                if (peer.key == wanted) continue;
                try {
                    if (marker(root / peer.key) == record)
                        cache.remember_persisted(batch->pack->capture, peer.draw,
                                                 peer.artifact, batch->pack_digest);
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
    void remember(const Path& frame, const gpu::SubmissionCapture& capture, const gpu::CommandEvent& draw) {
        if (root.empty()) return;
        const auto target = root / key(capture, draw);
        try {
            const auto dir = std::filesystem::canonical(frame);
            const auto record = digest(dir / "pack/pack.json") + "\n" + dir.string();
            write_record(target, record);
            if (exported.size() < 4096 || exported.contains(target.filename().string()))
                exported[target.filename().string()] = record.substr(0, 64);
        } catch (const std::exception&) { std::clog << "RT_SHADER_STORE_SKIPPED\n"; }
    }
};
}
