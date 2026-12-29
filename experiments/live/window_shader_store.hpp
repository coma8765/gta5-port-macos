#pragma once

#include "../gpu/realtime_shader_cache.hpp"
#include "shader_projection.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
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
    using Pack = gpu::VerifiedShaderPack;
    using Keys = std::set<std::string>;
    using Clock = std::chrono::steady_clock;
    static long long micros(Clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    }
    struct Batch {
        std::shared_ptr<const Pack> pack;
        std::string record;
        std::vector<const Pack::Draw*> draws;
    };
    Path root;
    gpu::VerifiedShaderPacks packs;
    std::shared_future<std::string> compiler;
    std::stop_token session;
    std::string host;
    // Only aliases actually used from this session's fresh exports are written.
    std::map<std::string, std::string> exported;
    Keys written;
    std::mutex mutex;
    std::condition_variable_any changed;
    // Only the current cache owner publishes to the GPU cache. Keep a small
    // lookahead of owned, fully validated captures, never borrowed guest bytes.
    static constexpr size_t lookahead = 4;
    std::deque<std::shared_ptr<Batch>> pending;
    std::string loading;
    std::jthread loader; // joins before the handoff slot and mutex are destroyed

    static std::vector<uint8_t> read(const Path& path, size_t limit) {
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path)))
            throw std::runtime_error("shader_store_file");
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        const auto end = file.tellg();
        if (end <= 0 || static_cast<uintmax_t>(end) > limit) throw std::runtime_error("shader_store_size");
        std::vector<uint8_t> bytes(static_cast<size_t>(end));
        file.seekg(0);
        if (!file.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) ||
            file.peek() != std::char_traits<char>::eof())
            throw std::runtime_error("shader_store_read");
        return bytes;
    }
    static bool valid_key(std::string_view key) {
        return key.size() == 64 && key.find_first_not_of("0123456789abcdef") == key.npos;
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
        const auto bytes = read(path, 4161);
        std::string record(bytes.begin(), bytes.end());
        if (record.size() < 67 || !valid_key(record.substr(0, 64)) || record[64] != '\n' ||
            record[65] != '/' || record.find_first_of("\n\r\0", 65, 3) != record.npos) return {};
        return record;
    }
    bool same_host(const std::string& record) const {
        const auto pin = read(root / ("host-" + record.substr(0, 64)), 64);
        return std::ranges::equal(pin, host);
    }
    std::shared_ptr<const Pack> verified(const std::string& record) {
        if (!same_host(record)) throw gpu::Error{"shader_store_host_mismatch", 0};
        const Path dir = record.substr(65);
        if (std::filesystem::canonical(dir) != dir) return {};
        auto pack = packs.restore(dir, record.substr(0, 64));
        // Setup and import run concurrently. Only an actual store candidate
        // needs the worker identity. Prepared v2 hits keep their own pins.
        if (pack && compiler.valid() && pack->draws.front().artifact.imported->toolchain != compiler.get())
            throw gpu::Error{"realtime_prewarm_identity_mismatch", 0};
        return pack;
    }
    // A proof belongs to one packet. Never substitute a sibling with the
    // same shader key or speculate on a proof without a live request.
    static const Pack::Draw* candidate(const Pack& pack, const std::string& key,
                                       const gpu::SubmissionCapture* capture = nullptr,
                                       const gpu::CommandEvent* draw = nullptr) {
        const Pack::Draw* match = nullptr;
        for (const auto& item : pack.draws) {
            if (item.key != key) continue;
            if (item.artifact.storage)
                return capture && draw && gpu::realtime_shader_proof_matches(item.artifact, *capture, *draw)
                    ? &item : nullptr;
            if (!match) match = &item;
        }
        return match;
    }
    std::unique_ptr<Batch> load(const std::string& record, const Keys& wanted) {
        auto batch = std::make_unique<Batch>();
        batch->record = record;
        batch->pack = verified(record);
        if (!batch->pack) return {};
        for (const auto& key : wanted)
            if (auto* item = candidate(*batch->pack, key)) batch->draws.push_back(item);
        // A stale marker cannot veto a verified sibling in the same pack.
        if (batch->draws.empty()) return {};
        return batch;
    }
    std::shared_ptr<const Pack> demand(const std::string& record, const std::string& wanted) {
        {
            std::unique_lock lock(mutex);
            if (!changed.wait(lock, session, [&] { return loading != record; })) return {};
        }
        // Recheck dependencies and the marker even when an alias source
        // is already resident in the draw cache.
        auto pack = verified(record);
        return pack && marker(root / wanted) == record ? pack : nullptr;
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
        const auto bytes = read(file, 194);
        const std::string record(bytes.begin(), bytes.end());
        if (record.size() != 194 || !record.starts_with(wanted + "\n") || record[129] != '\n') return false;
        const auto source = record.substr(65, 64);
        const auto pack = record.substr(130);
        if (!valid_key(source) || !valid_key(pack) || source == wanted) return false;
        const auto origin = marker(root / source);
        if (!origin.starts_with(pack + "\n")) return false;
        auto from = demand(origin, source);
        if (!from) return false;
        const auto* item = candidate(*from, source);
        if (!item || read(file, 194) != bytes) return false;
        cache.remember_persisted(from->capture, item->draw, item->artifact, pack);
        return cache.restore_alias(capture, draw, source, pack);
    }

    // A compiler request may omit previous hits. Reconstruct the only
    // permitted projection from the original packet offsets and compare
    // its complete contents, including all mutable inputs, before writing.
    static bool matches_request(const Pack& pack, const gpu::SubmissionCapture& capture,
                                std::span<const gpu::CommandEvent* const> draws,
                                std::span<const gpu::Snapshot> memory) {
        if (pack.capture == capture) return true;
        if (pack.draws.size() != draws.size()) return false;
        const auto frame = gpu::CommandReducer{}.reduce_frame({capture.commands.words, memory},
            capture.commands.address, gpu::FramePolicy::generic);
        std::vector<size_t> selected;
        size_t ordinal = 0;
        for (const auto& event : frame.events) {
            const auto* packet = std::get_if<gpu::CommandEvent>(&event);
            if (!packet || packet->kind != gpu::CommandKind::draw) continue;
            if (selected.size() < draws.size() && packet->offset == draws[selected.size()]->offset)
                selected.push_back(ordinal);
            ++ordinal;
        }
        return selected.size() == draws.size() && pack.capture == project_shaders(capture, selected);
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
            try { batch = load(record, wanted); }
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
    explicit WindowShaderStore(Path directory, std::string expected_toolchain = {})
        : root(std::move(directory)), packs(std::move(expected_toolchain)) {
        if (root.empty()) return;
        struct stat info{};
        if (!root.is_absolute() || (::mkdir(root.c_str(), 0700) && errno != EEXIST) ||
            ::lstat(root.c_str(), &info) || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() ||
            (info.st_mode & 0077))
            throw std::runtime_error("shader_store_requires_private_directory");
        host = gpu::realtime_shader_host();
    }
    void preload(std::shared_future<std::string> pin = {}, std::stop_token owner = {}) {
        if (root.empty() || loader.joinable()) return;
        compiler = std::move(pin);
        session = owner;
        loader = std::jthread([this](std::stop_token stop) {
            try { prepare(stop); }
            catch (const std::exception&) { std::clog << "RT_SHADER_PRELOAD_SKIPPED\n"; }
            {
                std::lock_guard lock(mutex);
                loading.clear();
            }
            changed.notify_all();
        });
    }
    void cancel() { loader.request_stop(); }
    // Admit only ready candidates. A requested key can also be restored directly.
    size_t drain(Cache& cache) {
        if (!loader.joinable()) return 0;
        const auto start = Clock::now(), deadline = start + std::chrono::milliseconds(1);
        size_t count = 0, examined = 0;
        std::shared_ptr<Batch> checked;
        bool current = false;
        while (!session.stop_requested() && Clock::now() < deadline) {
            std::unique_lock lock(mutex);
            if (pending.empty()) break;
            auto batch = pending.front();
            const auto& item = *batch->draws.back();
            batch->draws.pop_back();
            if (batch->draws.empty()) {
                pending.pop_front();
                changed.notify_one();
            }
            lock.unlock();
            ++examined;
            try {
                // Revalidate once per pack per drain, outside the handoff
                // lock. A removed marker only invalidates its own draw.
                if (checked != batch) {
                    checked = batch;
                    current = false;
                    current = same_host(batch->record) && batch->pack->current();
                }
                if (current && marker(root / item.key) == batch->record)
                    count += cache.remember_persisted(batch->pack->capture, item.draw, item.artifact,
                                                       batch->record.substr(0, 64));
            } catch (const gpu::Error&) {}
            catch (const std::exception&) {}
        }
        if (examined)
            std::fprintf(stderr, "RT_SHADER_PRELOAD %zu startup=0 examined=%zu elapsed_us=%lld\n",
                         count, examined, micros(start));
        return count;
    }
    bool restore(Cache& cache, const gpu::SubmissionCapture& capture, const gpu::CommandEvent& draw,
                 std::string_view* reason = nullptr) {
        const auto result = [reason](bool hit, const char* why) {
            if (reason) *reason = why;
            return hit;
        };
        if (root.empty()) return result(false, "shader_store_disabled");
        const auto wanted = key(capture, draw);
        try {
            if (std::filesystem::symlink_status(root / wanted).type() == std::filesystem::file_type::not_found) {
                if (!std::filesystem::exists(root / ("alias-" + wanted))) return result(false, "shader_store_miss");
                const bool hit = restore_alias(cache, capture, draw, wanted);
                return result(hit, hit ? "shader_store_alias" : "shader_store_stale_alias");
            }
            const auto record = marker(root / wanted);
            if (record.empty()) return result(false, "shader_store_invalid_marker");
            auto pack = demand(record, wanted);
            if (!pack) return result(false, "shader_store_stale_marker");
            const auto* item = candidate(*pack, wanted, &capture, &draw);
            const auto pack_digest = record.substr(0, 64);
            if (!item) return result(false, "shader_store_draw_mismatch");
            gpu::validate_realtime_shader_inputs(item->artifact.draw, draw, snapshots(capture), item->artifact.storage);
            if (!cache.remember_persisted(pack->capture, item->draw, item->artifact, pack_digest))
                return result(false, "shader_store_not_admitted");
            // Small projected requests commonly contain several misses in
            // one pack. Admit verified siblings only if their own markers
            // still name this exact pack. Do not displace a live entry or
            // spend reserved seed slots to speculate on future draws.
            const auto& peers = pack->draws;
            if (peers.size() <= 32) for (const auto& peer : peers) {
                if (!cache.has_spare_capacity()) break;
                if (peer.key == wanted || candidate(*pack, peer.key) != &peer) continue;
                try {
                    if (marker(root / peer.key) == record)
                        cache.remember_persisted(pack->capture, peer.draw,
                                                 peer.artifact, pack_digest);
                } catch (const gpu::Error&) { /* keep the requested exact hit */ }
                catch (const std::exception&) { /* independently stale marker */ }
            }
            return result(true, "shader_store_exact");
        } catch (const gpu::Error& error) { return result(false, error.reason); }
        catch (const std::exception&) { return result(false, "shader_store_file"); }
    }
    void remember_alias(const Cache::Frame& frame) { remember_alias(frame.last_range_hit()); }
    void remember_alias(const Cache::Frame::RangeHit& alias) {
        if (root.empty() || written.size() >= 4096) return;
        const auto& [target, source, pack] = alias;
        if (target.empty() || written.contains(target)) return;
        const auto it = exported.find(source);
        if (it == exported.end() || !it->second.starts_with(pack + "\n")) return;
        try {
            if (std::filesystem::symlink_status(root / target).type() != std::filesystem::file_type::not_found ||
                marker(root / source) != it->second || !verified(it->second)) return;
            write_record(root / ("alias-" + target), target + "\n" + source + "\n" + pack);
            written.insert(target);
        } catch (const gpu::Error&) { std::clog << "RT_SHADER_ALIAS_SKIPPED\n"; }
        catch (const std::exception&) { std::clog << "RT_SHADER_ALIAS_SKIPPED\n"; }
    }
    struct Publication {
        std::string record;
        Keys names;
    };
    // Reimport outside the session lock. A valid on-disk pack must be the
    // same one that supplied the draw, even if the worker files changed.
    Publication stage(const Path& frame, const gpu::SubmissionCapture& capture,
                      std::span<const gpu::CommandEvent* const> draws, std::string_view expected = {}) {
        if (root.empty() || draws.empty()) return {};
        try {
            const auto dir = std::filesystem::canonical(frame);
            const auto hash = gpu::realtime_shader_digest(read(dir / "pack/pack.json", gpu::max_compiled_draw_bytes));
            if (!expected.empty() && hash != expected) throw std::runtime_error("shader_store_pack_mismatch");
            const auto record = hash + "\n" + dir.string();
            if (record.size() > 4161 || record.find_first_of("\n\r\0", 65, 3) != record.npos)
                throw std::runtime_error("shader_store_path");
            const auto pack = packs.restore(dir, hash);
            if (!pack) return {};
            const auto memory = snapshots(capture);
            gpu::RealtimeShaderKeys keys(capture, memory);
            gpu::CompiledDrawBindings bindings(capture);
            Keys names;
            for (const auto* draw : draws) {
                if (!draw) throw std::runtime_error("shader_store_missing_draw");
                const auto item = std::ranges::find_if(pack->draws,
                    [&](const auto& item) { return item.draw.offset == draw->offset; });
                if (item == pack->draws.end() || item->key != keys.key(*draw) ||
                    !gpu::realtime_shader_proof_matches(item->artifact, capture, *draw))
                    throw std::runtime_error("shader_store_draw_mismatch");
                bindings.validate(item->artifact.draw, *draw);
                names.insert(item->key);
            }
            if (!matches_request(*pack, capture, draws, memory) || !pack->current())
                throw std::runtime_error("shader_store_request_mismatch");
            return {record, std::move(names)};
        } catch (const gpu::Error& e) { std::clog << "RT_SHADER_STORE_SKIPPED " << e.reason << '\n'; }
        catch (const std::exception&) { std::clog << "RT_SHADER_STORE_SKIPPED\n"; }
        return {};
    }
    bool publish(const Publication& prepared) {
        const auto& [record, names] = prepared;
        if (names.empty()) return false;
        try {
            const auto hash = record.substr(0, 64);
            write_record(root / ("host-" + hash), host);
            for (const auto& name : names) {
                write_record(root / name, record);
                if (exported.size() < 4096 || exported.contains(name)) exported[name] = record;
            }
            return true;
        } catch (const std::exception&) { std::clog << "RT_SHADER_STORE_SKIPPED\n"; }
        return false;
    }
    bool remember_batch(const Path& frame, const gpu::SubmissionCapture& capture,
                        std::span<const gpu::CommandEvent* const> draws) {
        return publish(stage(frame, capture, draws));
    }
    bool remember(const Path& frame, const gpu::SubmissionCapture& capture, const gpu::CommandEvent& draw) {
        const auto* entry = &draw;
        return remember_batch(frame, capture, {&entry, 1});
    }
};
}
