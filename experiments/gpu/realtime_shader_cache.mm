#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <sys/utsname.h>
#import <CommonCrypto/CommonDigest.h>

#include "realtime_shader_cache.hpp"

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
    if (!std::filesystem::is_regular_file(path)) fail("realtime_shader_file_unavailable");
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) fail("realtime_shader_file_unavailable");
    const auto end = input.tellg();
    if (end <= 0 || static_cast<uintmax_t>(end) > limit)
        fail("realtime_shader_file_size");
    std::vector<uint8_t> bytes(static_cast<size_t>(end));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) || input.peek() != EOF)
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

bool is_digest(std::string_view value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == value.npos;
}

// The optional proof can itself be a link in an existing prepared library.
// Only absence permits a proof-free import. A broken link is a stale input.
bool has_proof(const std::filesystem::path& path) {
    return std::filesystem::symlink_status(path).type() != std::filesystem::file_type::not_found;
}
}

std::string realtime_shader_digest(std::span<const uint8_t> bytes) {
    LibraryDigest hash;
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), hash.data());
    std::string text;
    text.reserve(hash.size() * 2);
    constexpr auto hex = "0123456789abcdef";
    for (const auto byte : hash) {
        text += hex[byte >> 4];
        text += hex[byte & 15];
    }
    return text;
}

std::string realtime_shader_host() {
    static const std::string host = [] {
        @autoreleasepool {
            struct utsname os{};
            if (uname(&os)) fail("realtime_shader_host_unavailable");
            const auto device = MTLCreateSystemDefaultDevice();
            const auto identity = std::string("metal-replay-14\n") + os.machine + "\n" + os.version + "\n" +
                std::to_string(device.registryID);
            return realtime_shader_digest({reinterpret_cast<const uint8_t*>(identity.data()), identity.size()});
        }
    }();
    return host;
}

bool realtime_shader_proof_matches(const OrderedReplayArtifact& artifact, const SubmissionCapture& capture,
                                   const CommandEvent& event) {
    if (!artifact.storage) return true;
    const auto& draw = artifact.shared_draw ? *artifact.shared_draw : artifact.draw;
    return artifact.imported && artifact.imported->storage == artifact.storage &&
        draw.packet_word_offset == event.offset && draw.queue == capture.queue_id && draw.sequence == capture.sequence &&
        draw.first_vertex == event.first_vertex() && draw.vertex_count == event.count &&
        artifact.imported->capture == realtime_shader_digest(encode_submission(capture));
}

bool VerifiedShaderPack::current() const {
    return has_proof(proof) == inputs.files.contains(proof.string()) && inputs.current();
}

struct VerifiedShaderPacks::State {
    struct Entry {
        std::filesystem::path root;
        std::string digest;
        std::shared_ptr<const VerifiedShaderPack> pack;
        size_t bytes;
    };
    std::string toolchain;
    std::mutex mutex;
    std::list<Entry> recent;
};

VerifiedShaderPacks::VerifiedShaderPacks(std::string compiler) : state(std::make_unique<State>()) {
    if (!compiler.empty() && !is_digest(compiler)) fail("invalid_realtime_shader_toolchain");
    state->toolchain = std::move(compiler);
}
VerifiedShaderPacks::~VerifiedShaderPacks() = default;

std::shared_ptr<const VerifiedShaderPack> VerifiedShaderPacks::restore(
        const std::filesystem::path& root, const std::string& digest) {
    if (!root.is_absolute() || !is_digest(digest)) fail("invalid_realtime_shader_source");
    // Never hold the handoff lock across disk I/O or import validation.
    std::shared_ptr<const VerifiedShaderPack> hit;
    {
        std::lock_guard lock(state->mutex);
        auto& recent = state->recent;
        for (auto it = recent.begin(); it != recent.end(); ++it) {
            if (it->root != root || it->digest != digest) continue;
            hit = it->pack;
            recent.splice(recent.begin(), recent, it);
            break;
        }
    }
    if (hit && hit->current()) return hit;

    auto result = std::make_shared<VerifiedShaderPack>();
    const auto path = root / "frame.ps5s";
    const auto bytes = read_file(path, max_submission_bytes);
    auto& capture = result->capture;
    capture = decode_submission(bytes);
    if (capture.origin != Origin::live) fail("realtime_shader_source_not_live");
    auto& inputs = result->inputs;
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), inputs.files[path.string()].data());
    result->proof = root / "draw70-storage-proof.json";
    auto artifacts = import_realtime_shader_artifacts(capture, bytes,
        (root / "export/frame.json").c_str(), (root / "pack/pack.json").c_str(),
        has_proof(result->proof) ? result->proof.c_str() : nullptr, digest.c_str(),
        state->toolchain.empty() ? nullptr : state->toolchain.c_str(), &inputs);
    size_t retained = bytes.size();
    result->draws.reserve(artifacts.size());
    for (auto& artifact : artifacts) {
        retained += artifact.library->size() +
            (artifact.draw.vertex.spirv.size() + artifact.draw.fragment.spirv.size()) * sizeof(Word);
        const auto& origin = *artifact.imported;
        result->draws.push_back({origin.key, origin.packet, std::move(artifact)});
    }
    if (!result->current()) fail("realtime_shader_changed_during_import");
    constexpr size_t budget = 64u << 20;
    if (retained <= budget) {
        const auto size = retained;
        std::lock_guard lock(state->mutex);
        auto& recent = state->recent;
        recent.remove_if([&](const auto& item) { return item.root == root; });
        for (const auto& item : recent) retained += item.bytes;
        while (recent.size() >= 8 || retained > budget) {
            retained -= recent.back().bytes;
            recent.pop_back();
        }
        recent.push_front({root, digest, result, size});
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
    std::string toolchain;
    bool reuse_ranges{};
    uint64_t range_hits{};
    explicit State(Capacity capacity, bool optimized)
        : share(optimized), entries(extended ? Capacity::extended : capacity) {}
    RealtimeShaderCacheEntries entries;
    struct IndexSource {
        std::filesystem::path root;
        std::unordered_set<std::string> keys;
        std::string pack_digest, toolchain;
    };
    std::vector<IndexSource> sources;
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
    void load(const IndexSource& source) {
        @autoreleasepool {
            const auto& root = source.root;
            auto pending = source.keys;
            std::vector<std::pair<std::string, std::string>> ranges;
            std::vector<std::pair<std::string, OrderedReplayArtifact>> validated;
            const auto bytes = read_file(root / "frame.ps5s", max_submission_bytes);
            const auto capture = decode_submission(bytes);
            if (capture.origin != Origin::live) fail("realtime_shader_source_not_live");
            const auto path = root / "export/frame.json";
            const auto pack = root / "pack/pack.json";
            const auto proof = root / "draw70-storage-proof.json";
            auto artifacts = import_realtime_shader_artifacts(capture, bytes, path.c_str(), pack.c_str(),
                has_proof(proof) ? proof.c_str() : nullptr,
                source.pack_digest.empty() ? nullptr : source.pack_digest.c_str(),
                source.toolchain.empty() ? nullptr : source.toolchain.c_str());
            // An explicitly selected worker supersedes incompatible seed
            // configurations without modifying their on-disk index.
            if (!toolchain.empty() && artifacts.front().imported->toolchain != toolchain) {
                for (const auto& key : pending) deferred.erase(key);
                entries.release_seeds(pending.size());
                return;
            }
            const auto snapshots = resources(capture);
            RealtimeShaderKeys keys(capture, snapshots, share);
            for (auto& artifact : artifacts) {
                const auto& origin = *artifact.imported;
                if (!pending.erase(origin.key)) continue;
                const auto& draw = origin.packet;
                artifact.library = intern(artifact.library, draw.offset);
                if (reuse_ranges && !source.toolchain.empty() && artifact.accepts_range(draw.first_vertex(), draw.count)) {
                    std::string family;
                    keys.key(draw, &family);
                    ranges.emplace_back(std::move(family), origin.key);
                }
                if (share) artifact = shared(std::move(artifact));
                validated.emplace_back(origin.key, std::move(artifact));
            }
            if (!pending.empty()) fail("realtime_shader_index_coverage");
            // Publish only after the complete source has passed validation.
            for (auto& [key, artifact] : validated) {
                if (!entries.seed(key, std::move(artifact))) fail("duplicate_realtime_shader_index_key");
                deferred.erase(key);
            }
            for (const auto& [family, key] : ranges) entries.index_range(family, key);
        }
    }

    const OrderedReplayArtifact* find(const std::string& key, Source& source) {
        if (const auto* entry = entries.lookup(key, &source)) return entry;
        auto it = deferred.find(key);
        if (it == deferred.end()) return nullptr;
        struct Done {
            std::function<void(bool)>& callback;
            ~Done() { callback(false); }
        } done{loading};
        loading(true);
        load(sources.at(it->second));
        return entries.lookup(key, &source);
    }
};

RealtimeShaderCache::RealtimeShaderCache(const std::filesystem::path& directory, Bootstrap bootstrap, bool optimized,
                                         Capacity capacity, std::function<void(bool)> loading, bool reuse_ranges,
                                         std::string expected_toolchain)
    : state(std::make_unique<State>(capacity, optimized)) {
    @autoreleasepool {
        state->reuse_ranges = optimized && reuse_ranges;
        if (!expected_toolchain.empty() && !is_digest(expected_toolchain)) fail("invalid_realtime_shader_toolchain");
        state->toolchain = std::move(expected_toolchain);
        const auto index_path = directory / "index.json";
        if (realtime_shader_index_missing(directory)) {
            if (bootstrap != Bootstrap::on_demand) fail("realtime_shader_compiler_unavailable");
            return;
        }
        const auto index = read_file(index_path, 4u * 1024 * 1024);
        const auto document = object([NSJSONSerialization JSONObjectWithData:
            [NSData dataWithBytes:index.data() length:index.size()] options:0 error:nil]);
        if (![@2 isEqual:document[@"version"]]) fail("unsupported_realtime_shader_index");
        const auto checked_digest = [](id field) {
            auto text = string_field(field);
            if (!is_digest(text)) fail("invalid_realtime_prewarm_digest");
            return text;
        };
        id pin = document[@"prewarm_toolchain_sha256"];
        const auto compiler = pin ? checked_digest(pin) : std::string{};
        if (!state->reuse_ranges || !pin) state->loading = std::move(loading);
        const size_t source_limit = state->entries.capacity() == 4096 ? 512 : 128;
        for (id item in rows(document[@"sources"], source_limit)) @autoreleasepool {
            const auto source = object(item);
            const auto root = std::filesystem::path(string_field(source[@"frame_directory"]));
            if (!root.is_absolute()) fail("invalid_realtime_shader_source");
            std::unordered_set<std::string> pending;
            for (id key in rows(source[@"keys"], 128)) {
                auto text = string_field(key);
                if (!is_digest(text) || !pending.insert(std::move(text)).second)
                    fail("invalid_realtime_shader_index_key");
            }
            if (pending.empty()) fail("invalid_realtime_shader_empty_source");

            const size_t index = state->sources.size();
            for (const auto& key : pending) {
                if (state->deferred.size() >= state->entries.capacity()) fail("realtime_shader_index_entry_limit");
                if (!state->deferred.emplace(key, index).second) fail("duplicate_realtime_shader_index_key");
            }
            State::IndexSource next{root, std::move(pending), {}, {}};
            // Verify every declared pin, even for deferred or exact-only loads.
            if (pin || source[@"pack_sha256"]) next.pack_digest = checked_digest(source[@"pack_sha256"]);
            if (id ranges = source[@"share_ranges"]) {
                if (!pin || CFGetTypeID((__bridge CFTypeRef)ranges) != CFBooleanGetTypeID())
                    fail("invalid_realtime_shader_index");
                if ([ranges boolValue]) next.toolchain = compiler;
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
    if (artifact.shared_draw || artifact.rebound_range) fail("expected_owned_realtime_shader");
    const auto& source = artifact.imported;
    const auto module_hash = [](const CompiledModule& module) {
        return realtime_shader_digest({reinterpret_cast<const uint8_t*>(module.spirv.data()),
                                       module.spirv.size() * sizeof(Word)});
    };
    if (!source || !artifact.library || source->library.lock() != artifact.library ||
        source->vertex != module_hash(artifact.draw.vertex) || source->fragment != module_hash(artifact.draw.fragment) ||
        source->storage != artifact.storage || (artifact.range_independent && !source->range_independent) ||
        (artifact.basis_offset && artifact.basis_offset != source->basis_offset))
        fail("unverified_realtime_shader_artifact", event.offset);
    if ((!pack_digest.empty() && pack_digest != source->pack) ||
        (!state->toolchain.empty() && state->toolchain != source->toolchain))
        fail("realtime_prewarm_identity_mismatch", event.offset);
    validate_compiled_draw(artifact.draw, capture, event);
    if (!realtime_shader_proof_matches(artifact, capture, event))
        fail("compiled_storage_proof_identity_mismatch", event.offset);
    const auto snapshots = resources(capture);
    std::string family;
    const bool alias = state->reuse_ranges && !persisted;
    const bool retain = state->reuse_ranges && persisted && !pack_digest.empty() &&
                        artifact.accepts_range(event.first_vertex(), event.count);
    const auto key = RealtimeShaderKeys(capture, snapshots).key(event, (alias || retain) ? &family : nullptr);
    if (key != source->key) fail("realtime_shader_input_mismatch", event.offset);
    validate_realtime_shader_inputs(artifact.draw, event, snapshots, artifact.storage);
    // Deferred entries already own slots. Inserting even an identical dynamic
    // entry would make the subsequent whole-pack seed fail as a duplicate.
    if (state->deferred.contains(key) || state->entries.lookup(key)) return false;
    auto candidate = state->share ? state->shared(artifact) : artifact;
    candidate.library = state->intern(candidate.library, event.offset);
    // Older retained packs may come from a different translation toolchain.
    // They can prove an exact key but must never authorize sibling ranges.
    if (persisted) candidate.range_independent = false;
    state->entries.remember(key, candidate, persisted ? Source::restored : Source::memory);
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
    validate_realtime_shader_inputs(candidate.draw, event, snapshots, candidate.storage);
    // The alias itself cannot serve as a source, even for a matching family.
    state->entries.remember(target, state->shared(std::move(candidate)), Source::restored);
    return state->entries.lookup(target) != nullptr;
}

RealtimeShaderCache::Frame::Frame(const RealtimeShaderCache& cache, const SubmissionCapture& capture)
    : cache(cache), capture(capture), snapshots(resources(capture)), keys(capture, snapshots, cache.state->share),
      bindings(capture, cache.state->share) {}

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
    alias = {};
    const auto key = keys.key(event);
    const auto* found = cache.state->find(key, source);
    const bool range_hit = !found && cache.state->reuse_ranges;
    if (range_hit) {
        std::string family;
        keys.key(event, &family);
        found = cache.state->entries.lookup_range(family, event.first_vertex(), event.count, &alias.source, &source);
    }
    if (!found) fail("realtime_shader_cache_miss", event.offset);

    const auto& compiled = found->shared_draw ? *found->shared_draw : found->draw;
    validate_realtime_shader_inputs(compiled, event, snapshots, found->storage);
    auto result = *found;
    result.draw.queue = capture.queue_id;
    result.draw.sequence = capture.sequence;
    result.draw.packet_word_offset = event.offset;
    // Keep the imported first/count on exact hits.
    if (range_hit) {
        result.rebound_range = true;
        result.draw.first_vertex = event.first_vertex();
        result.draw.vertex_count = event.count;
    }
    if (result.shared_draw) {
        result.draw.vertex.guest_entry = compiled.vertex.guest_entry;
        result.draw.fragment.guest_entry = compiled.fragment.guest_entry;
    }
    bindings.validate(result.draw, event);
    if (range_hit) {
        alias.target = key;
        alias.pack = found->imported->pack;
        ++cache.state->range_hits;
    }
    return result;
}

} // namespace ps5::gpu
