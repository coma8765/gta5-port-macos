#include <algorithm>
#include <array>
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

void check(bool condition) {
    if (!condition) throw std::runtime_error("window shader store regression");
}

void reject(const fs::path& path) {
    try { Store invalid(path); }
    catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "shader_store_requires_private_directory");
        return;
    }
    check(false);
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
            writer.remember(dir, capture, *draw);
        }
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
            check(reader.prewarm(cache) == 1);
            check(!reader.prewarm(cache));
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
            const auto pack = std::string(64, 'a');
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
            const auto pack = std::string(64, 'a');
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
        check(!reader.prewarm(cache, std::chrono::milliseconds(0)));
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

int main(int argc, char** argv) {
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
    check(!disabled.prewarm(empty) && !disabled.drain(empty));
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
    check(!enabled.prewarm(empty) && !enabled.drain(empty));
    if (argc == 2) roundtrip(argv[1], root);
    if (argc == 3 && std::string_view(argv[1]) == "--measure") measure(argv[2], root);
}
