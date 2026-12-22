#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>

#include "realtime_shader_cache.hpp"
#include "realtime_shader_cache_entries.hpp"

#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <list>
#include <string_view>
#include <unordered_set>

namespace ps5::gpu {
namespace {
[[noreturn]] void fail(const char* reason, size_t offset = 0) {
    throw Error{reason, offset, 0, 0, "realtime_shader_cache"};
}

std::vector<uint8_t> read_file(const std::filesystem::path& path, size_t limit) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) fail("realtime_shader_file_unavailable");
    const auto end = input.tellg();
    if (end <= 0 || static_cast<uintmax_t>(end) > limit)
        fail("realtime_shader_file_size");
    std::vector<uint8_t> bytes(static_cast<size_t>(end));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), bytes.size()))
        fail("realtime_shader_file_read_failed");
    return bytes;
}

NSArray* rows(id value, size_t limit) {
    if (![value isKindOfClass:NSArray.class] || [value count] > limit)
        fail("invalid_realtime_shader_index");
    return value;
}

NSDictionary* object(id value) {
    if (![value isKindOfClass:NSDictionary.class]) fail("invalid_realtime_shader_index");
    return value;
}

std::string string_field(id value) {
    if (![value isKindOfClass:NSString.class]) fail("invalid_realtime_shader_index");
    NSString* string = value;
    const char* encoded = string.UTF8String;
    const size_t size = [string lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    if (!encoded || !size || size > 4096 || std::char_traits<char>::length(encoded) != size)
        fail("invalid_realtime_shader_index");
    return {encoded, size};
}

std::vector<Snapshot> resources(const SubmissionCapture& capture) {
    std::vector<Snapshot> snapshots;
    snapshots.reserve(capture.resources.size());
    for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
    return snapshots;
}

using Library = std::shared_ptr<const std::vector<uint8_t>>;
using LibraryDigest = std::array<unsigned char, CC_SHA256_DIGEST_LENGTH>;
}

struct VerifiedShaderPacks::State {
    struct Entry {
        std::filesystem::path root;
        std::string digest;
        LibraryDigest capture;
        ArtifactReadSet dependencies;
        std::shared_ptr<const VerifiedShaderPack> pack;
        size_t bytes;
    };
    std::mutex mutex;
    std::list<std::shared_ptr<const Entry>> recent;
};

VerifiedShaderPacks::VerifiedShaderPacks() : state(std::make_unique<State>()) {}
VerifiedShaderPacks::~VerifiedShaderPacks() = default;

std::shared_ptr<const VerifiedShaderPack> VerifiedShaderPacks::restore(
        const std::filesystem::path& root, const std::string& digest) {
    if (!root.is_absolute() || digest.size() != 64 ||
        digest.find_first_not_of("0123456789abcdef") != digest.npos)
        fail("invalid_realtime_shader_source");
    const auto bytes = read_file(root / "frame.ps5s", 16u << 20);
    const auto proof = root / "draw70-storage-proof.json";
    const bool has_proof = std::filesystem::exists(proof);
    LibraryDigest capture_hash;
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), capture_hash.data());
    // Keep proof-dependent packs on the full importer. Never hold the
    // handoff lock across I/O, parsing, or GPU-side validation.
    std::shared_ptr<const State::Entry> hit;
    if (!has_proof) {
        std::lock_guard lock(state->mutex);
        auto& recent = state->recent;
        for (auto it = recent.begin(); it != recent.end(); ++it) {
            if ((*it)->root != root || (*it)->digest != digest || (*it)->capture != capture_hash) continue;
            hit = *it;
            recent.splice(recent.begin(), recent, it);
            break;
        }
    }
    if (hit && hit->dependencies.current()) return hit->pack;

    auto result = std::make_shared<VerifiedShaderPack>();
    auto& capture = result->capture;
    capture = decode_submission(bytes);
    if (capture.origin != Origin::live) fail("realtime_shader_source_not_live");
    ArtifactReadSet dependencies;
    auto artifacts = import_realtime_shader_artifacts(capture, bytes,
        (root / "export/frame.json").c_str(), (root / "pack/pack.json").c_str(),
        has_proof ? proof.c_str() : nullptr, digest.c_str(), nullptr, has_proof ? nullptr : &dependencies);
    const auto memory = resources(capture);
    RealtimeShaderKeys keys(capture, memory);
    const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, memory},
        capture.commands.address, FramePolicy::generic);
    size_t retained = bytes.size();
    result->draws.reserve(artifacts.size());
    for (const auto& event : frame.events) {
        const auto* draw = std::get_if<CommandEvent>(&event);
        if (!draw || draw->kind != CommandKind::draw) continue;
        auto& artifact = artifacts.at(result->draws.size());
        retained += artifact.library->size() +
            (artifact.draw.vertex.spirv.size() + artifact.draw.fragment.spirv.size()) * sizeof(Word);
        result->draws.push_back({keys.key(*draw), *draw, std::move(artifact)});
    }
    if (result->draws.size() != artifacts.size()) fail("realtime_shader_source_draw_count");
    // Bound the number of manifests and total retained code and capture payload.
    constexpr size_t budget = 64u << 20;
    if (!has_proof && retained <= budget) {
        auto entry = std::make_shared<const State::Entry>(State::Entry{
            root, digest, capture_hash, std::move(dependencies), result, retained});
        std::lock_guard lock(state->mutex);
        auto& recent = state->recent;
        recent.remove_if([&](const auto& item) { return item->root == root; });
        for (const auto& item : recent) retained += item->bytes;
        while (recent.size() >= 8 || retained > budget) {
            retained -= recent.back()->bytes;
            recent.pop_back();
        }
        recent.push_front(std::move(entry));
    }
    return result;
}

struct RealtimeShaderCache::State {
    static bool enabled(const char* name) {
        const char* value = std::getenv(name);
        return value && std::string_view(value) == "1";
    }
    const bool extended = enabled("PS5_RT_RENDER_16MS") && enabled("PS5_RT_EXTENDED_INDEX");
    const bool share;
    bool reuse_ranges{};
    uint64_t range_hits{};
    explicit State(Capacity capacity, bool optimized)
        : share(optimized), entries(extended ? Capacity::extended : capacity) {}
    RealtimeShaderCacheEntries entries;
    struct Source {
        std::filesystem::path root;
        std::unordered_set<std::string> keys;
        std::string pack_digest, toolchain;
    };
    std::vector<Source> sources;
    std::unordered_map<std::string, size_t> deferred;
    // The interning table never keeps evicted dynamic code alive.
    std::map<LibraryDigest, std::weak_ptr<const std::vector<uint8_t>>> libraries;

    Library intern(const Library& library, size_t offset) {
        if (!library || library->empty() || library->size() > max_compiled_draw_bytes)
            fail("missing_realtime_shader_library", offset);
        LibraryDigest digest;
        CC_SHA256(library->data(), static_cast<CC_LONG>(library->size()), digest.data());
        if (auto it = libraries.find(digest); it != libraries.end()) {
            if (auto previous = it->second.lock()) {
                if (previous != library && *previous != *library)
                    fail("conflicting_realtime_shader_library", offset);
                return previous;
            }
        }
        if (libraries.size() >= entries.capacity() * 2)
            std::erase_if(libraries, [](const auto& pair) { return pair.second.expired(); });
        if (libraries.size() < entries.capacity() * 2) libraries[digest] = library;
        return library;
    }
    std::function<void(bool)> loading;
    OrderedReplayArtifact shared(OrderedReplayArtifact artifact) const {
        artifact.shared_draw = std::make_shared<const CompiledDraw>(std::move(artifact.draw));
        artifact.draw = {};
        artifact.draw.first_vertex = artifact.shared_draw->first_vertex;
        artifact.draw.vertex_count = artifact.shared_draw->vertex_count;
        return artifact;
    }

    // Regular indexes may mix compiler configurations. Only a prepared
    // index explicitly pinning both pack and compiler can supply ranges.
    void load(const Source& source) {
        @autoreleasepool {
            const auto& root = source.root;
            auto pending = source.keys;
            std::vector<std::pair<std::string, std::string>> ranges;
            std::vector<std::pair<std::string, OrderedReplayArtifact>> validated;
            const auto bytes = read_file(root / "frame.ps5s", 16u * 1024 * 1024);
            const auto capture = decode_submission(bytes);
            if (capture.origin != Origin::live) fail("realtime_shader_source_not_live");
            const auto path = root / "export/frame.json";
            const auto pack = root / "pack/pack.json";
            const auto proof = root / "draw70-storage-proof.json";
            auto artifacts = import_realtime_shader_artifacts(capture, bytes, path.c_str(), pack.c_str(),
                std::filesystem::exists(proof) ? proof.c_str() : nullptr,
                source.pack_digest.empty() ? nullptr : source.pack_digest.c_str(),
                source.toolchain.empty() ? nullptr : source.toolchain.c_str());
            const auto snapshots = resources(capture);
            RealtimeShaderKeys keys(capture, snapshots, share);
            const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
                capture.commands.address, FramePolicy::generic);
            size_t ordinal = 0;
            for (const auto& event : frame.events) {
                const auto* draw = std::get_if<CommandEvent>(&event);
                if (!draw || draw->kind != CommandKind::draw) continue;
                if (ordinal >= artifacts.size()) fail("realtime_shader_source_draw_count", draw->offset);
                auto& artifact = artifacts[ordinal++];
                std::string family;
                const auto key = keys.key(*draw, source.toolchain.empty() ? nullptr : &family);
                if (!pending.erase(key)) continue;
                artifact.library = intern(artifact.library, draw->offset);
                if (artifact.shared_draw) fail("expected_owned_realtime_shader");
                if (!family.empty() && artifact.accepts_range(draw->first_vertex(), draw->count))
                    ranges.emplace_back(std::move(family), key);
                if (share) artifact = shared(std::move(artifact));
                validated.emplace_back(key, std::move(artifact));
            }
            if (ordinal != artifacts.size() || !pending.empty()) fail("realtime_shader_index_coverage");
            // Publish only after the complete source has passed validation.
            for (auto& [key, artifact] : validated) {
                if (!entries.seed(key, std::move(artifact))) fail("duplicate_realtime_shader_index_key");
                deferred.erase(key);
            }
            for (const auto& [family, key] : ranges) entries.index_range(family, key);
        }
    }

    const OrderedReplayArtifact* find(const std::string& key) {
        if (const auto* entry = entries.lookup(key)) return entry;
        auto it = deferred.find(key);
        if (it == deferred.end()) return nullptr;
        struct Done {
            std::function<void(bool)>& callback;
            ~Done() { callback(false); }
        } done{loading};
        loading(true);
        load(sources.at(it->second));
        return entries.lookup(key);
    }
};

RealtimeShaderCache::RealtimeShaderCache(const std::filesystem::path& directory, Bootstrap bootstrap, bool optimized,
                                         Capacity capacity, std::function<void(bool)> loading, bool reuse_ranges)
    : state(std::make_unique<State>(capacity, optimized)) {
    @autoreleasepool {
        state->reuse_ranges = optimized && reuse_ranges;
        const auto index_path = directory / "index.json";
        if (realtime_shader_index_missing(directory)) {
            if (bootstrap != Bootstrap::on_demand) fail("realtime_shader_compiler_unavailable");
            return;
        }
        if (!std::filesystem::is_regular_file(index_path)) fail("realtime_shader_file_unavailable");
        const auto index = read_file(index_path, 4u * 1024 * 1024);
        const auto document = object([NSJSONSerialization JSONObjectWithData:
            [NSData dataWithBytes:index.data() length:index.size()] options:0 error:nil]);
        if (![@2 isEqual:document[@"version"]]) fail("unsupported_realtime_shader_index");
        const auto checked_digest = [](id field) {
            auto text = string_field(field);
            if (text.size() != 64 || text.find_first_not_of("0123456789abcdef") != text.npos)
                fail("invalid_realtime_prewarm_digest");
            return text;
        };
        const bool prewarm = state->reuse_ranges && document[@"prewarm_toolchain_sha256"];
        const auto compiler = prewarm ? checked_digest(document[@"prewarm_toolchain_sha256"]) : std::string{};
        if (!prewarm) state->loading = std::move(loading);
        const size_t source_limit = state->entries.capacity() == 4096 ? 512 : 128;
        for (id item in rows(document[@"sources"], source_limit)) @autoreleasepool {
            const auto source = object(item);
            const auto root = std::filesystem::path(string_field(source[@"frame_directory"]));
            if (!root.is_absolute()) fail("invalid_realtime_shader_source");
            std::unordered_set<std::string> pending;
            for (id key in rows(source[@"keys"], 128)) {
                auto text = string_field(key);
                if (text.size() != 64 || !pending.insert(std::move(text)).second)
                    fail("invalid_realtime_shader_index_key");
            }
            if (pending.empty()) fail("invalid_realtime_shader_empty_source");

            const size_t index = state->sources.size();
            for (const auto& key : pending) {
                if (state->deferred.size() >= state->entries.capacity()) fail("realtime_shader_index_entry_limit");
                if (!state->deferred.emplace(key, index).second) fail("duplicate_realtime_shader_index_key");
            }
            State::Source next{root, std::move(pending), {}, {}};
            if (prewarm) {
                next.pack_digest = checked_digest(source[@"pack_sha256"]);
                if ([@YES isEqual:source[@"share_ranges"]]) next.toolchain = compiler;
            }
            state->sources.push_back(std::move(next));
        }
        if (state->deferred.empty()) fail("empty_realtime_shader_index");
        state->entries.reserve_seeds(state->deferred.size());
        if (!state->loading) {
            for (auto& source : state->sources) state->load(source);
        }
    }
}

RealtimeShaderCache::~RealtimeShaderCache() = default;

bool RealtimeShaderCache::has_spare_capacity() const { return state->entries.has_spare_capacity(); }

uint64_t RealtimeShaderCache::range_hits() const { return state->range_hits; }

void RealtimeShaderCache::remember(const SubmissionCapture& capture, const CommandEvent& event,
                                   const OrderedReplayArtifact& artifact) {
    admit(capture, event, artifact, false);
}

bool RealtimeShaderCache::remember_persisted(const SubmissionCapture& capture, const CommandEvent& event,
                                             const OrderedReplayArtifact& artifact,
                                             const std::string& pack_digest) {
    return admit(capture, event, artifact, true, pack_digest);
}

bool RealtimeShaderCache::admit(const SubmissionCapture& capture, const CommandEvent& event,
                                const OrderedReplayArtifact& artifact, bool persisted,
                                const std::string& pack_digest) {
    if (artifact.shared_draw) fail("expected_owned_realtime_shader");
    const auto snapshots = resources(capture);
    std::string family;
    const bool alias = state->reuse_ranges && !persisted;
    const bool retain = state->reuse_ranges && persisted && !pack_digest.empty() &&
                        artifact.accepts_range(event.first_vertex(), event.count);
    const auto key = RealtimeShaderKeys(capture, snapshots).key(event, (alias || retain) ? &family : nullptr);
    // Deferred entries already own slots. Inserting even an identical dynamic
    // entry would make the subsequent whole-pack seed fail as a duplicate.
    if (state->deferred.contains(key) || state->entries.lookup(key)) return false;
    auto candidate = state->share ? state->shared(artifact) : artifact;
    if (state->share) candidate.library = state->intern(candidate.library, event.offset);
    // Older retained packs may come from a different translation toolchain.
    // They can prove an exact key but must never authorize sibling ranges.
    if (persisted) candidate.range_independent = false;
    state->entries.remember(key, candidate);
    if (alias) state->entries.index_range(family, key);
    if (retain) state->entries.retain_provenance(key, std::move(family), pack_digest);
    return state->entries.lookup(key) != nullptr;
}

bool RealtimeShaderCache::restore_alias(const SubmissionCapture& capture, const CommandEvent& event,
                                        const std::string& source, const std::string& pack_digest) {
    if (!state->reuse_ranges) return false;
    const auto snapshots = resources(capture);
    std::string family;
    const auto target = RealtimeShaderKeys(capture, snapshots).key(event, &family);
    if (source == target || state->deferred.contains(target) || state->entries.lookup(target)) return false;
    const auto* from = state->entries.retained(source, family, pack_digest);
    if (!from || !from->shared_draw || from->storage ||
        (from->basis_offset && !from->accepts_range(event.first_vertex(), event.count))) return false;
    auto candidate = *from;
    candidate.basis_offset.reset();
    candidate.draw = *candidate.shared_draw;
    candidate.shared_draw.reset();
    candidate.draw.queue = capture.queue_id;
    candidate.draw.sequence = capture.sequence;
    candidate.draw.packet_word_offset = event.offset;
    candidate.draw.first_vertex = event.first_vertex();
    candidate.draw.vertex_count = event.count;
    validate_compiled_draw(candidate.draw, capture, event);
    // The alias itself cannot serve as a source, even for a matching family.
    state->entries.remember(target, state->shared(std::move(candidate)));
    return state->entries.lookup(target) != nullptr;
}

RealtimeShaderCache::Frame::Frame(const RealtimeShaderCache& cache, const SubmissionCapture& capture)
    : cache(cache), capture(capture), snapshots(resources(capture)), keys(capture, snapshots, cache.state->share) {}

OrderedReplayArtifact RealtimeShaderCache::Frame::bind(const CommandEvent& event) {
    auto result = bind_for_replay(event);
    if (result.shared_draw) {
        result.draw.vertex = result.shared_draw->vertex;
        result.draw.fragment = result.shared_draw->fragment;
        result.shared_draw.reset();
        if (result.rebound_range) result.basis_offset.reset();
        result.rebound_range = false;
    }
    return result;
}

OrderedReplayArtifact RealtimeShaderCache::Frame::bind_for_replay(const CommandEvent& event) {
    alias.first.clear();
    alias.second.clear();
    const auto key = keys.key(event);
    const auto* found = cache.state->find(key);
    const bool range_hit = !found && cache.state->reuse_ranges;
    if (range_hit) {
        std::string family;
        keys.key(event, &family);
        found = cache.state->entries.lookup_range(family, event.first_vertex(), event.count, &alias.second);
    }
    if (!found) fail("realtime_shader_cache_miss", event.offset);

    auto result = *found;
    if (range_hit) {
        // Only the live packet fields change. Keep the immutable modules
        // shared and retain any basis proof for the replay-side range check.
        result.rebound_range = bool(result.shared_draw);
        if (!result.shared_draw) result.basis_offset.reset();
        alias.first = key;
        ++cache.state->range_hits;
    }
    result.draw.queue = capture.queue_id;
    result.draw.sequence = capture.sequence;
    result.draw.packet_word_offset = event.offset;
    // The key includes first/count. Preserve the imported values on shared
    // hits so the live binding check also verifies the exact range.
    if (!result.shared_draw || range_hit) {
        result.draw.first_vertex = event.first_vertex();
        result.draw.vertex_count = event.count;
    }
    return result;
}

} // namespace ps5::gpu
