#include <algorithm>
#include <array>
#include <spawn.h>
#include <crt_externs.h>
#include <sys/wait.h>
#include <source_location>
#include "../gpu/realtime_shader_fixture.hpp"
#include "../../experiments/live/window_shader_store.hpp"

using namespace ps5;
using Store = runtime::live_profile::WindowShaderStore;
using Cache = gpu::RealtimeShaderCache;
namespace fs = std::filesystem;

namespace {
struct Scratch {
    fs::path path;
    Scratch() {
        auto pattern = (fs::temp_directory_path() / "window-store-XXXXXX").string();
        if (!::mkdtemp(pattern.data())) throw std::runtime_error("mkdtemp");
        path = pattern;
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

void check(bool condition, std::source_location site = std::source_location::current()) {
    if (!condition) throw std::runtime_error("window shader store regression at " + std::to_string(site.line()));
}

void reject(const fs::path& path) {
    try { Store invalid(path); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "shader_store_requires_private_directory");
        return;
    }
    check(false);
}

namespace fixture = shader_fixture;

std::string contents(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

// A fixed synthetic pipeline consumes the linked pair and the current
// vertex bytes. These are work counts, not Metal timings or rendered pixels.
struct Session {
    fs::path root;
    Cache cache;
    Store store;
    fixture::Compiler worker;
    std::set<std::string> pipelines;
    size_t restored{}, resident{};

    explicit Session(const fs::path& path)
        : root(path), cache(root, Cache::Bootstrap::on_demand, true, Cache::Capacity::extended, {}, true,
                            fixture::toolchain), store(root / "store", fixture::toolchain) {}

    std::string run(const gpu::SubmissionCapture& input) {
        const auto draw = fixture::draw(input);
        Cache::Frame frame(cache, input);
        gpu::OrderedReplayArtifact bound;
        try {
            bound = frame.bind(draw);
            ++resident;
        } catch (const gpu::Error& e) {
            check(std::string_view(e.reason) == "realtime_shader_cache_miss");
            if (store.restore(cache, input, draw)) {
                ++restored;
            } else {
                size_t next = worker.pairs.size();
                while (fs::exists(root / ("request-" + std::to_string(next)))) ++next;
                const auto dir = root / ("request-" + std::to_string(next));
                const auto digest = worker.write_pack(input, dir);
                gpu::VerifiedShaderPacks packs(fixture::toolchain);
                const auto pack = packs.restore(dir, digest);
                cache.remember(input, draw, pack->draws.at(0).artifact);
                check(store.remember(dir, input, draw));
            }
            bound = frame.bind(draw);
        }
        gpu::validate_compiled_draw(bound.draw, input, draw);
        const auto memory = fixture::snapshots(input);
        const auto vertices = gpu::PrimitiveViews(draw, memory, gpu::FramePolicy::generic).checked_vertices();
        const auto pipeline = pipelines.emplace(fixture::binary(*bound.library)).first;
        return fixture::hash(*pipeline + std::string(fixture::binary(vertices.bytes)));
    }

    void counts(const char* label, size_t stages, size_t pairs, size_t created, size_t disk, size_t reused) const {
        std::cout << label << " stages=" << worker.stages.size() << " links=" << worker.pairs.size()
                  << " pipelines=" << pipelines.size() << " restored=" << restored
                  << " resident=" << resident << std::endl;
        check(worker.stages.size() == stages && worker.pairs.size() == pairs && pipelines.size() == created &&
              restored == disk && resident == reused);
    }
};

void restart(char* executable, const fs::path& root) {
    Session session(root);
    const auto input = fixture::capture();
    auto expected = session.run(input);
    session.counts("cold", 2, 1, 1, 0, 0);
    auto changed = input;
    fixture::resource(changed, fixture::vertices).bytes[16] ^= 1;
    auto current = session.run(changed);
    check(current != expected);
    session.counts("mutable", 2, 1, 1, 0, 1);

    // An independent input at the very same sequence needs only a new PS.
    changed = input;
    fixture::resource(changed, fixture::fragment).bytes.back() ^= 1;
    auto second = session.run(changed);
    check(second != expected);
    session.counts("new-fragment", 3, 2, 2, 0, 1);

    // Exec resets all cache, pack, pipeline and simulated compiler state.
    auto directory = root.string();
    char mode[] = "--restore";
    char* args[]{executable, mode, directory.data(), expected.data(), current.data(), second.data(), nullptr};
    pid_t pid;
    check(posix_spawn(&pid, executable, nullptr, nullptr, args, *_NSGetEnviron()) == 0);
    int status{};
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // Corruption of the second library must leave the first pair usable.
    fixture::save(root / "request-1/pack/pair.metallib", "partial");
    Session repair(root);
    check(repair.run(input) == expected);
    repair.counts("unaffected", 0, 0, 1, 1, 0);
    check(repair.run(changed) == second);
    check(contents(root / "request-1/pack/pair.metallib") == "partial");
    repair.counts("repair", 2, 1, 2, 1, 0);
    Session repaired(root);
    check(repaired.run(input) == expected && repaired.run(changed) == second);
    repaired.counts("repaired", 0, 0, 2, 2, 0);
}

void warm(const fs::path& root, const char* expected, const char* current, const char* second) {
    Session session(root);
    auto input = fixture::capture();
    check(session.run(input) == expected);
    session.counts("restart", 0, 0, 1, 1, 0);
    fixture::resource(input, fixture::vertices).bytes[16] ^= 1;
    ++input.sequence;
    check(session.run(input) == current);
    session.counts("warm-mutable", 0, 0, 1, 1, 1);
    input = fixture::capture();
    fixture::resource(input, fixture::fragment).bytes.back() ^= 1;
    check(session.run(input) == second);
    session.counts("warm-second", 0, 0, 2, 2, 1);
}

void test_publication(const fs::path& root) {
    const auto input = fixture::capture();
    const auto draw = fixture::draw(input);
    const auto key = gpu::realtime_shader_key(input, draw, fixture::snapshots(input));
    const auto dir = root / "completed", markers = root / "markers";
    Store store(markers, fixture::toolchain);
    const auto hash = fixture::write_pack(input, dir);
    const auto marker = markers / key, pin = markers / ("host-" + hash);
    check(store.stage(dir, input, std::array{&draw}, std::string(64, '0')).names.empty());
    check(store.remember(dir, input, draw));
    const auto record = contents(marker);
    const auto host = contents(pin);
    check(record == hash + "\n" + fs::canonical(dir).string() && host == gpu::realtime_shader_host());

    auto other = input;
    fixture::resource(other, fixture::vertices).bytes[16] ^= 1;
    // Same key and sequence, but this is a different compiler request.
    check(!store.remember(dir, other, fixture::draw(other)));
    const auto bad = root / "incomplete";
    fixture::write_pack(input, bad);
    fs::remove(bad / "export/fragment.spv");
    check(!store.remember(bad, input, draw));
    fixture::write_pack(input, bad, fixture::other_toolchain);
    check(!store.remember(bad, input, draw));
    // The declared digest alone cannot attest to the actual producer.
    const auto pack_file = bad / "pack/pack.json";
    auto forged = contents(pack_file);
    forged.replace(forged.find(fixture::version2), fixture::version2.size(), fixture::version1);
    const auto forged_digest = fixture::save(pack_file, forged);
    try {
        gpu::VerifiedShaderPacks{}.restore(bad, forged_digest);
        check(false);
    } catch (const gpu::Error& e) {
        check(std::string_view(e.reason) == "realtime_shader_toolchain_mismatch");
    }
    check(contents(marker) == record && contents(pin) == host);

    const auto miss = [&](Store& reader, std::string_view expected) {
        Cache cache(root, Cache::Bootstrap::on_demand, true);
        std::string_view reason;
        check(!reader.restore(cache, input, draw, &reason));
        check(reason == expected);
        try { Cache::Frame(cache, input).bind(draw); }
        catch (const gpu::Error& e) {
            check(std::string_view(e.reason) == "realtime_shader_cache_miss");
            return;
        }
        check(false);
    };
    Store incompatible(markers, fixture::other_toolchain);
    miss(incompatible, "realtime_prewarm_identity_mismatch");
    {
        std::promise<std::string> identity;
        Store reader(markers);
        reader.preload(identity.get_future().share());
        identity.set_value(std::string(fixture::other_toolchain));
        miss(reader, "realtime_prewarm_identity_mismatch");
    }
    fixture::save(pin, std::string(64, '0'));
    miss(store, "shader_store_host_mismatch");
    fs::remove(pin);
    miss(store, "shader_store_file");
    fixture::save(pin, host);
    const auto library = dir / "pack/pair.metallib";
    const auto original = contents(library);
    fixture::save(library, "partial");
    miss(store, "ordered_pack_library_hash_mismatch");
    fixture::save(library, original);
    const auto module = dir / "export/fragment.spv";
    const auto code = contents(module);
    auto damaged = code;
    damaged.back() ^= 1;
    fixture::save(module, damaged);
    miss(store, "compiled_module_hash_mismatch");
    fixture::save(module, code);
    const auto reflection = dir / "export/vertex.json";
    const auto metadata = contents(reflection);
    fixture::save(reflection, metadata + " ");
    miss(store, "ordered_pack_stage_identity_mismatch");
    fixture::save(reflection, metadata);
    check(contents(marker) == record && contents(pin) == host);

    // Stale alias sources cannot be resurrected through a resident source.
    const auto moved = fixture::capture(9, 0x23000);
    const auto moved_draw = fixture::draw(moved);
    Cache fresh(root, Cache::Bootstrap::on_demand, true, Cache::Capacity::extended, {}, true);
    auto source = gpu::VerifiedShaderPacks{}.restore(dir, hash);
    fresh.remember(input, draw, source->draws.front().artifact);
    Cache::Frame current(fresh, moved);
    current.bind_for_replay(moved_draw);
    const auto alias = markers / ("alias-" + gpu::realtime_shader_key(moved, moved_draw, fixture::snapshots(moved)));
    // A different pack may own the same exact source key by publication time.
    fixture::write_pack(other, bad);
    check(store.remember(bad, other, fixture::draw(other)));
    store.remember_alias(current);
    check(!fs::exists(alias));
    check(store.remember(dir, input, draw));
    store.remember_alias(current);
    check(fs::is_regular_file(alias));
    Cache preloaded(root, Cache::Bootstrap::on_demand, true, Cache::Capacity::extended, {}, true);
    check(store.restore(preloaded, input, draw));
    fs::remove(library);
    check(!store.restore(preloaded, moved, moved_draw));
    fixture::save(library, original);
    check(store.restore(preloaded, moved, moved_draw));
    fs::create_symlink("missing", dir / "draw70-storage-proof.json");
    miss(store, "compiled_artifact_unavailable");
    fs::remove(dir / "draw70-storage-proof.json");
    fs::rename(marker, markers / ".publish-pending");
    fs::create_symlink(".publish-pending", marker);
    miss(store, "shader_store_file");
    fs::remove(marker);
    miss(store, "shader_store_miss");
    fs::rename(markers / ".publish-pending", marker);
    Cache cache(root, Cache::Bootstrap::on_demand, true);
    check(store.restore(cache, other, fixture::draw(other)));
    check(Cache::Frame(cache, other).bind(fixture::draw(other)).library != nullptr);

    auto full = input;
    full.commands.words.insert(full.commands.words.end(), {0xc0012d00, 9, 2});
    const auto last = fixture::draw(full);
    const auto projected = runtime::live_profile::project_shaders(full, std::array<size_t, 1>{1});
    fixture::write_pack(projected, root / "projected");
    const gpu::CommandEvent* both[]{&last, &draw};
    const auto last_key = gpu::realtime_shader_key(full, last, fixture::snapshots(full));
    check(!store.remember_batch(root / "projected", full, both));
    check(!fs::exists(markers / last_key) && contents(marker) == record);
    check(store.remember(root / "projected", full, last));
    check(store.restore(cache, full, last));
    gpu::validate_compiled_draw(Cache::Frame(cache, full).bind(last).draw, full, last);
}

// Time the actual store and per-frame bind paths using a private completed
// projection. The initial import is from disk, not a fresh shader compile.
void measure(const fs::path& dir, const fs::path& root) {
    using namespace std::chrono;
    std::ifstream file(dir / "frame.ps5s", std::ios::binary);
    std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(file), {});
    auto capture = gpu::decode_submission(bytes);
    std::vector<gpu::Snapshot> resources;
    for (const auto& r : capture.resources) resources.push_back({r.address, r.bytes});
    const auto reduced = gpu::CommandReducer{}.reduce_frame({capture.commands.words, resources},
        capture.commands.address, gpu::FramePolicy::generic);
    std::vector<const gpu::CommandEvent*> draws;
    const auto index = root / "markers";
    {
        Store writer(index);
        for (const auto& event : reduced.events) {
            const auto* draw = std::get_if<gpu::CommandEvent>(&event);
            if (!draw || draw->kind != gpu::CommandKind::draw) continue;
            draws.push_back(draw);
        }
        check(writer.remember_batch(dir, capture, draws));
    }
    check(!draws.empty());
    Store reader(index);
    auto run = [&](Cache& cache, bool warm) {
        auto start = steady_clock::now();
        Cache::Frame frame(cache, capture);
        size_t restores = 0;
        for (const auto* draw : draws) {
            gpu::OrderedReplayArtifact bound;
            try { bound = frame.bind_for_replay(*draw); }
            catch (const gpu::Error& e) {
                check(!warm && std::string_view(e.reason) == "realtime_shader_cache_miss");
                check(reader.restore(cache, capture, *draw));
                ++restores;
                bound = frame.bind_for_replay(*draw);
            }
            check(bound.library && !bound.library->empty());
            auto owned = bound.draw;
            if (bound.shared_draw) {
                owned.vertex = bound.shared_draw->vertex;
                owned.fragment = bound.shared_draw->fragment;
            }
            gpu::validate_compiled_draw(owned, capture, *draw);
        }
        if (!warm && draws.size() <= 32) check(restores == 1);
        return duration_cast<microseconds>(steady_clock::now() - start).count();
    };
    Cache cache(root, Cache::Bootstrap::on_demand, true);
    const auto initial = run(cache, false);
    std::array<long long, 21> warm{}, retained{};
    for (size_t i = 0; i < warm.size(); ++i) {
        warm[i] = run(cache, true);
        Cache empty(root, Cache::Bootstrap::on_demand, true);
        retained[i] = run(empty, false);
    }
    std::sort(warm.begin(), warm.end());
    std::sort(retained.begin(), retained.end());
    std::cout << capture.sequence << ',' << draws.size() << ',' << initial << ','
              << retained[10] << ',' << retained[19] << ',' << warm[10] << ',' << warm[19] << '\n';
}

// Optional private test. Pass an existing completed frame request directory.
void roundtrip(const fs::path& dir, const fs::path& root) {
    std::ifstream file(dir / "frame.ps5s", std::ios::binary);
    std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(file), {});
    auto capture = gpu::decode_submission(bytes);
    std::vector<gpu::Snapshot> resources;
    for (const auto& r : capture.resources) resources.push_back({r.address, r.bytes});
    const auto frame = gpu::CommandReducer{}.reduce_frame({capture.commands.words, resources},
        capture.commands.address, gpu::FramePolicy::generic);
    const gpu::CommandEvent* first = nullptr;
    for (const auto& event : frame.events) {
        auto* draw = std::get_if<gpu::CommandEvent>(&event);
        if (draw && draw->kind == gpu::CommandKind::draw) {
            first = draw;
            break;
        }
    }
    check(first);
    // Re-reduce two different count packets from the same source. Only the
    // count actually used by a successful range lookup may survive restart.
    const auto aliases = root / "aliases";
    auto target = capture;
    target.commands.words[first->offset + 1] += 3;
    auto sibling = capture;
    sibling.commands.words[first->offset + 1] += 6;
    auto reduced = [&](const auto& submission) {
        return gpu::CommandReducer{}.reduce_frame({submission.commands.words, resources},
            submission.commands.address, gpu::FramePolicy::generic).events;
    };
    auto first_draw = [&](const auto& submission) {
        for (auto& event : reduced(submission))
            if (auto* draw = std::get_if<gpu::CommandEvent>(&event); draw && draw->offset == first->offset)
                return *draw;
        throw std::runtime_error("missing draw");
    };
    const auto changed = first_draw(target), unseen = first_draw(sibling);
    const auto target_key = gpu::realtime_shader_key(target, changed, resources);
    const auto alias_file = aliases / ("alias-" + target_key);
    const auto proof = dir / "draw70-storage-proof.json";
    auto artifacts = gpu::import_realtime_shader_artifacts(capture, bytes, (dir / "export/frame.json").c_str(),
        (dir / "pack/pack.json").c_str(), fs::exists(proof) ? proof.c_str() : nullptr);
    if (artifacts.at(0).accepts_range(changed.first_vertex(), changed.count)) {
        {
            // Verification must never take the secondary lookup.
            Cache exact(root, Cache::Bootstrap::on_demand, true, Cache::Capacity::extended, {}, false);
            exact.remember(capture, *first, artifacts.front());
            bool missed = false;
            try { Cache::Frame(exact, target).bind(changed); }
            catch (const gpu::Error& e) { missed = std::string_view(e.reason) == "realtime_shader_cache_miss"; }
            check(missed && !exact.range_hits());
        }
        {
            Store writer(aliases);
            Cache cache(root, Cache::Bootstrap::on_demand, true, Cache::Capacity::extended, {}, true);
            cache.remember(capture, *first, artifacts.front());
            writer.remember(dir, capture, *first);
            Cache::Frame current(cache, target);
            auto bound = current.bind(changed);
            gpu::validate_compiled_draw(bound.draw, target, changed);
            check(cache.range_hits() == 1 && bound.library == artifacts.front().library);
            writer.remember_alias(current);
            check(fs::is_regular_file(alias_file));
        }
        {
            Store reader(aliases);
            Cache cache(root, Cache::Bootstrap::on_demand, true, Cache::Capacity::extended, {}, true);
            reader.preload();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!reader.drain(cache)) {
                check(std::chrono::steady_clock::now() < deadline);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            check(!reader.drain(cache));
            // A warm source alone must not bind an unobserved range.
            check(!reader.restore(cache, sibling, unseen));
            check(reader.restore(cache, target, changed));
            gpu::validate_compiled_draw(Cache::Frame(cache, target).bind(changed).draw, target, changed);
        }
        {
            Store reader(aliases);
            Cache cache(root, Cache::Bootstrap::on_demand, true, Cache::Capacity::extended, {}, true);
            check(reader.restore(cache, target, changed));
            auto bound = Cache::Frame(cache, target).bind(changed);
            gpu::validate_compiled_draw(bound.draw, target, changed);
            check(!bound.range_independent && cache.range_hits() == 0);
            check(!reader.restore(cache, sibling, unseen));
            bool missed = false;
            try { Cache::Frame(cache, sibling).bind(unseen); }
            catch (const gpu::Error& e) { missed = std::string_view(e.reason) == "realtime_shader_cache_miss"; }
            check(missed);
        }
        {
            Store reader(aliases);
            Cache cache(root, Cache::Bootstrap::on_demand, true, Cache::Capacity::extended, {}, true);
            std::fstream file(alias_file, std::ios::in | std::ios::out);
            file.seekp(130);
            file << std::string(64, '0');
            file.close();
            check(!reader.restore(cache, target, changed));
        }
        {
            Cache cache(root, Cache::Bootstrap::on_demand, true, Cache::Capacity::extended, {}, true);
            const auto source = gpu::realtime_shader_key(capture, *first, resources);
            const auto pack = artifacts.front().imported->pack;
            check(cache.remember_persisted(capture, *first, artifacts.front(), pack));
            check(!cache.restore_alias(target, changed, source, std::string(64, 'b')));
            std::string family;
            gpu::RealtimeShaderKeys(capture, resources).key(*first, &family);
            bool incompatible = false;
            for (const auto& event : frame.events) {
                const auto* d = std::get_if<gpu::CommandEvent>(&event);
                if (!d || d->kind != gpu::CommandKind::draw) continue;
                std::string other;
                gpu::RealtimeShaderKeys(capture, resources).key(*d, &other);
                if (other == family) continue;
                check(!cache.restore_alias(capture, *d, source, pack));
                incompatible = true;
                break;
            }
            if (artifacts.size() > 1) check(incompatible);
            check(cache.restore_alias(target, changed, source, pack));
            check(!cache.restore_alias(sibling, unseen, target_key, pack));
        }
        {
            Cache cache(root, Cache::Bootstrap::on_demand, true, Cache::Capacity::extended, {}, true);
            auto unsafe = artifacts.front();
            unsafe.range_independent = false;
            unsafe.basis_offset.reset();
            const auto pack = artifacts.front().imported->pack;
            check(cache.remember_persisted(capture, *first, unsafe, pack));
            check(!cache.restore_alias(target, changed, gpu::realtime_shader_key(capture, *first, resources), pack));
        }
        std::cerr << "Exact alias roundtrip passed\n";
    }
    const auto index = root / "index";
    {
        Store writer(index);
        writer.remember(dir, capture, *first);
    }
    const auto key = gpu::realtime_shader_key(capture, *first, resources);
    {
        Cache cache(root, Cache::Bootstrap::on_demand, true);
        Store reader(index);
        check(reader.restore(cache, capture, *first));
        auto bound = Cache::Frame(cache, capture).bind(*first);
        gpu::validate_compiled_draw(bound.draw, capture, *first);
        check(bound.library && !bound.library->empty());
        check(!bound.range_independent);
        // A peer in the same imported pack has no authority without its
        // own marker, even though its modules have already been verified.
        for (const auto& event : frame.events) {
            auto* peer = std::get_if<gpu::CommandEvent>(&event);
            if (!peer || peer->kind != gpu::CommandKind::draw ||
                gpu::realtime_shader_key(capture, *peer, resources) == key) continue;
            bool missed = false;
            try { Cache::Frame(cache, capture).bind(*peer); }
            catch (const gpu::Error& e) { missed = std::string_view(e.reason) == "realtime_shader_cache_miss"; }
            check(missed);
            break;
        }
    }
    {
        const auto pinned = root / "pinned";
        fs::create_directory(pinned);
        std::ofstream(pinned / "index.json") <<
            R"({"version":2,"sources":[{"frame_directory":)" << fs::canonical(dir) <<
            R"(,"keys":[")" << key << R"("]}]})";
        int loads = 0;
        Cache cache(pinned, Cache::Bootstrap::require_index, true, Cache::Capacity::extended,
                    [&](bool active) { loads += active; }, true);
        Store reader(index);
        check(!reader.restore(cache, capture, *first));
        check(loads == 0);
        auto seeded = Cache::Frame(cache, capture).bind(*first);
        check(loads == 1);
        gpu::validate_compiled_draw(seeded.draw, capture, *first);
        check(!reader.restore(cache, capture, *first));
        check(loads == 1);
    }
    {
        Cache cache(root, Cache::Bootstrap::on_demand, true);
        Store reader(index);
        // Stale keys pointing at a valid pack cannot veto the real one.
        // They must not count as published, either.
        const auto stale = index / std::string(64, key.front() == 'a' ? 'b' : 'a');
        fs::copy_file(index / key, stale);
        reader.preload();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        size_t published = 0;
        for (;;) {
            published += reader.drain(cache);
            try {
                auto bound = Cache::Frame(cache, capture).bind(*first);
                gpu::validate_compiled_draw(bound.draw, capture, *first);
                check(published == 1 && !reader.drain(cache));
                break;
            } catch (const gpu::Error& e) {
                check(std::string_view(e.reason) == "realtime_shader_cache_miss");
                check(std::chrono::steady_clock::now() < deadline);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
    }
    Cache cache(root, Cache::Bootstrap::on_demand, true);
    Store reader(index);
    std::ofstream(index / key) << std::string(64, '0') << '\n' << fs::canonical(dir).string();
    check(!reader.restore(cache, capture, *first));
    std::ofstream(index / key) << "malformed";
    check(!reader.restore(cache, capture, *first));
    fs::remove(index / key);
    check(!reader.restore(cache, capture, *first));
}
}

int main(int argc, char** argv) try {
    if (argc == 6 && std::string_view(argv[1]) == "--restore") {
        warm(argv[2], argv[3], argv[4], argv[5]);
        return 0;
    }
    gpu::RealtimeShaderCacheEntries entries;
    check(entries.has_spare_capacity());
    gpu::RealtimeShaderCacheEntries reserved;
    reserved.reserve_seeds(reserved.capacity() - 1);
    check(reserved.has_spare_capacity());
    reserved.remember("dynamic", {});
    check(!reserved.has_spare_capacity());
    entries.remember("source", {});
    entries.retain_provenance("source", "family", "pack");
    check(entries.retained("source", "family", "pack"));
    check(!entries.retained("source", "different", "pack"));
    check(!entries.retained("source", "family", "different"));
    check(!entries.lookup_range("family"));
    check(entries.seed("pinned", {}));
    entries.retain_provenance("pinned", "family", "pack");
    check(!entries.retained("pinned", "family", "pack"));
    for (size_t i = 0; i < entries.capacity(); ++i) entries.remember(std::to_string(i), {});
    check(!entries.retained("source", "family", "pack"));
    check(entries.lookup("pinned"));
    Scratch scratch;
    const auto root = scratch.path;
    const auto directory = root / "private";
    Store disabled({});
    disabled.preload();
    Cache empty(root, Cache::Bootstrap::on_demand, true);
    check(!disabled.drain(empty));
    Store enabled(directory);
    check(fs::is_directory(directory));
    const auto unsafe = root / "unsafe";
    fs::create_directory(unsafe);
    fs::permissions(unsafe, fs::perms::group_read, fs::perm_options::add);
    reject(unsafe);
    reject("relative");
    fs::create_directory_symlink(directory, root / "link");
    reject(root / "link");
    std::ofstream(directory / std::string(64, '1')) << "truncated";
    std::ofstream(directory / std::string(64, '2')) << std::string(64, 'f') << "\n/no-such-frame";
    enabled.preload();
    enabled.preload();
    check(!enabled.drain(empty));
    if (argc == 1) {
        restart(argv[0], root);
        test_publication(root);
        roundtrip(root / "request-0", root);
    }
    if (argc == 2) roundtrip(argv[1], root);
    if (argc == 3 && std::string_view(argv[1]) == "--measure") measure(argv[2], root);
} catch (const gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
