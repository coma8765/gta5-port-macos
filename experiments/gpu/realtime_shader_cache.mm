#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>

#include "realtime_shader_cache.hpp"
#include "realtime_shader_cache_entries.hpp"

#include <cstdlib>
#include <fstream>
#include <map>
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

struct RealtimeShaderCache::State {
    static bool enabled(const char* name) {
        const char* value = std::getenv(name);
        return value && std::string_view(value) == "1";
    }
    const bool extended = enabled("PS5_RT_RENDER_16MS") && enabled("PS5_RT_EXTENDED_INDEX");
    explicit State(bool optimized) : share(optimized) {}
    const bool share;
    using Capacity = RealtimeShaderCacheEntries::Capacity;
    RealtimeShaderCacheEntries entries{extended ? Capacity::extended : Capacity::standard};

    OrderedReplayArtifact shared(OrderedReplayArtifact artifact) const {
        artifact.shared_draw = std::make_shared<const CompiledDraw>(std::move(artifact.draw));
        artifact.draw = {};
        artifact.draw.first_vertex = artifact.shared_draw->first_vertex;
        artifact.draw.vertex_count = artifact.shared_draw->vertex_count;
        return artifact;
    }
};

RealtimeShaderCache::RealtimeShaderCache(const std::filesystem::path& directory, Bootstrap bootstrap, bool optimized)
    : state(std::make_unique<State>(optimized)) {
    @autoreleasepool {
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
        std::map<LibraryDigest, Library> libraries;
        for (id item in rows(document[@"sources"], state->extended ? 512 : 128)) @autoreleasepool {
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

            const auto bytes = read_file(root / "frame.ps5s", 16u * 1024 * 1024);
            const auto capture = decode_submission(bytes);
            if (capture.origin != Origin::live) fail("realtime_shader_source_not_live");
            const auto path = root / "export/frame.json";
            const auto pack = root / "pack/pack.json";
            const auto proof = root / "draw70-storage-proof.json";
            auto artifacts = import_realtime_shader_artifacts(capture, bytes, path.c_str(), pack.c_str(),
                std::filesystem::exists(proof) ? proof.c_str() : nullptr);
            const auto snapshots = resources(capture);
            RealtimeShaderKeys keys(capture, snapshots, state->share);
            const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
                capture.commands.address, FramePolicy::generic);
            size_t ordinal = 0;
            for (const auto& event : frame.events) {
                const auto* draw = std::get_if<CommandEvent>(&event);
                if (!draw || draw->kind != CommandKind::draw) continue;
                if (ordinal >= artifacts.size()) fail("realtime_shader_source_draw_count", draw->offset);
                auto& artifact = artifacts[ordinal++];
                const auto key = keys.key(*draw);
                if (!pending.erase(key)) continue;
                if (!artifact.library || artifact.library->empty())
                    fail("missing_realtime_shader_library", draw->offset);
                LibraryDigest digest;
                const auto& library = *artifact.library;
                CC_SHA256(library.data(), static_cast<CC_LONG>(library.size()), digest.data());
                auto [existing, inserted] = libraries.try_emplace(digest, artifact.library);
                if (!inserted && *existing->second != library)
                    fail("conflicting_realtime_shader_library", draw->offset);
                artifact.library = existing->second;
                if (state->entries.size() >= state->entries.capacity()) fail("realtime_shader_index_entry_limit");
                if (artifact.shared_draw) fail("expected_owned_realtime_shader");
                if (state->share) artifact = state->shared(std::move(artifact));
                if (!state->entries.seed(key, std::move(artifact)))
                    fail("duplicate_realtime_shader_index_key", draw->offset);
            }
            if (ordinal != artifacts.size() || !pending.empty()) fail("realtime_shader_index_coverage");
        }
        if (state->entries.size() == 0) fail("empty_realtime_shader_index");
    }
}

RealtimeShaderCache::~RealtimeShaderCache() = default;

void RealtimeShaderCache::remember(const SubmissionCapture& capture, const CommandEvent& event,
                                   const OrderedReplayArtifact& artifact) {
    if (artifact.shared_draw) fail("expected_owned_realtime_shader");
    const auto snapshots = resources(capture);
    const auto key = realtime_shader_key(capture, event, snapshots);
    if (state->share) state->entries.remember(key, state->shared(artifact));
    else state->entries.remember(key, artifact);
}

RealtimeShaderCache::Frame::Frame(const RealtimeShaderCache& cache, const SubmissionCapture& capture)
    : cache(cache), capture(capture), snapshots(resources(capture)), keys(capture, snapshots, cache.state->share) {}

OrderedReplayArtifact RealtimeShaderCache::Frame::bind(const CommandEvent& event) {
    auto result = bind_for_replay(event);
    if (result.shared_draw) {
        result.draw.vertex = result.shared_draw->vertex;
        result.draw.fragment = result.shared_draw->fragment;
        result.shared_draw.reset();
    }
    return result;
}

OrderedReplayArtifact RealtimeShaderCache::Frame::bind_for_replay(const CommandEvent& event) {
    const auto key = keys.key(event);
    const auto* found = cache.state->entries.lookup(key);
    if (!found) fail("realtime_shader_cache_miss", event.offset);

    auto result = *found;
    result.draw.queue = capture.queue_id;
    result.draw.sequence = capture.sequence;
    result.draw.packet_word_offset = event.offset;
    // The key includes first/count. Preserve the imported values on shared
    // hits so the live binding check also verifies the exact range.
    if (!result.shared_draw) {
        result.draw.first_vertex = event.first_vertex();
        result.draw.vertex_count = event.count;
    }
    return result;
}

} // namespace ps5::gpu
