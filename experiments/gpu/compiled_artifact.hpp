#pragma once

#include "gpu/compiled_draw.hpp"
#include "gpu/resident_texture.hpp"
#include "gpu/metal/ordered_frame.hpp"

#include <functional>
#include <memory>
#include <map>
#include <string>

namespace ps5::cpu { struct GpuLease; }
namespace ps5::live { class UmaTransaction; }

namespace ps5::gpu {
CompiledDraw read_compiled_draw(std::span<const uint8_t> capture, const char* const paths[4]);
int replay_compiled_draw(const CompiledDraw&, const SubmissionCapture&, const char* const metal_paths[2],
                         bool pixels);
struct OfflineReadback {
    Word width{}, height{};
    std::vector<uint8_t> rgba;
};
int replay_ordered_frame(const SubmissionCapture&, std::span<const uint8_t> bytes, const char* manifest_path,
                         const char* registration_path, bool plan_only, size_t diagnostic_prefix = 0,
                         const char* metal_pack_path = nullptr, const char* storage_proof_path = nullptr,
                         bool validate_storage_only = false, const char* completion_dir = nullptr,
                         OfflineReadback* readback = nullptr);

struct OrderedStorageRange {
    Word array_element, bytes;
    bool operator==(const OrderedStorageRange&) const = default;
};

// Issued only by the verified importer. The guest key is independent of
// producer and host identity so prepared v2 indexes remain readable.
struct RealtimeShaderImport {
    CommandEvent packet;
    std::string key, pack, toolchain, capture, vertex, fragment;
    std::weak_ptr<const std::vector<uint8_t>> library;
    std::optional<OrderedStorageRange> storage;
    bool range_independent;
    std::optional<Word> basis_offset;
};

struct OrderedReplayArtifact {
    CompiledDraw draw;
    // The resolver obtains these immutable bytes from a validated shader pack.
    std::shared_ptr<const std::vector<uint8_t>> library;
    std::optional<OrderedStorageRange> storage;
    // For shared replay only, draw holds the live packet identity and
    // shared_draw owns both immutable modules from the validated import.
    std::shared_ptr<const CompiledDraw> shared_draw{};
    // Only set by the verified pack importer for unmodified, range-independent modules.
    bool range_independent{};
    // Validated constant in the triangle basis expression, including legacy packs.
    std::optional<Word> basis_offset{};

    // Set only by the cache after matching the verified range family.
    bool rebound_range{};
    std::shared_ptr<const RealtimeShaderImport> imported{};

    bool shared_range_matches() const {
        return shared_draw &&
            ((shared_draw->first_vertex == draw.first_vertex && shared_draw->vertex_count == draw.vertex_count) ||
             (rebound_range && accepts_range(draw.first_vertex, draw.vertex_count)));
    }

    bool accepts_range(Word first, Word count) const {
        if (storage) return false;
        if (!basis_offset) return range_independent;
        // VertexID starts at first. Unsigned subtraction must not wrap:
        // 2^32 is not divisible by three.
        return !range_independent && count && count % 3 == 0 && first <= INT32_MAX &&
               count <= INT32_MAX - first && first >= *basis_offset && (first - *basis_offset) % 3 == 0;
    }
};

// Resolve the current inputs without retaining borrowed guest memory.
// Fill, write and texture-backing checks remain mandatory at replay.
void validate_realtime_shader_inputs(const CompiledDraw&, const CommandEvent&,
                                     std::span<const Snapshot>, const std::optional<OrderedStorageRange>&);

// Exact files consumed by a successful import. A cache hit must recheck
// every recorded digest. Capture bytes are supplied separately by the caller.
struct ArtifactReadSet {
    std::map<std::string, std::array<unsigned char, 32>> files;
    bool current() const;
};

// Import verified shader artifacts before live replay begins. The resolver
// checks draw identity and guest resources again for every live submission.
std::vector<OrderedReplayArtifact> import_realtime_shader_artifacts(
    const SubmissionCapture&, std::span<const uint8_t> bytes, const char* manifest_path,
    const char* pack_path, const char* storage_proof_path = nullptr,
    const char* expected_pack = nullptr, const char* expected_toolchain = nullptr,
    ArtifactReadSet* dependencies = nullptr);

struct OrderedReplayBacking {
    std::array<Word, 8> descriptor;
    std::span<const uint8_t> bytes;
    const cpu::GpuLease* lease{};
};

struct OrderedReplayAttachment {
    TiledSurface surface;
    std::span<const uint8_t> bytes;
    std::shared_ptr<const ResidentTexture> resident{};
};

using FragmentObserver = std::function<void(Word, size_t, size_t, std::span<const uint8_t>)>;
struct HostTiming;
struct OrderedReplayInput {
    metal::ReplayRegistration registration;
    size_t flip_offset, writer_offset;
    bool after_suspend{};
    std::span<const OrderedReplayBacking> sampled_backings;
    std::span<const OrderedReplayAttachment> initial_attachments;
    bool async_gpu{};
    const metal::AdmittedFrame* admitted{};
    bool display{};
    const FragmentObserver* observe_fragment{}; // borrowed during synchronous encoding
    HostTiming* host_timing{}; // borrowed for the same call
    const cpu::GpuLease* resident_output{};
    const cpu::GpuLease* direct_flip{}; // exclusive, fenced output candidate
};

struct OrderedReplayResource {
    Address address;
    std::span<const uint8_t> bytes;
    SurfaceState writer;
    std::shared_ptr<const ResidentTexture> resident{};
};

struct OrderedReplayLabel {
    Address address;
    size_t offset, bytes;
    Address value;
};

struct OrderedReplayCompletion {
    Word queue{}, sequence{};
    FlipRequest flip{};
    TiledSurface surface{};
    SurfaceState writer{};
    std::vector<OrderedReplayResource> resources;
    std::vector<OrderedReplayLabel> labels;
    std::span<const uint8_t> rgba;
    // Owns RGBA and guest resource bytes for as long as they can be observed.
    std::shared_ptr<const void> byte_storage;
    std::shared_ptr<const void> display_buffer;
    size_t display_offset{};
    uint64_t plan_us{}, encode_us{}, wait_us{}, gpu_us{}, readback_us{};
    uint64_t gpu_commit_ns{}, gpu_complete_ns{};
    uint64_t prefix_encode_us{}, gpu_overlap_us{};
    bool split{};
    uint64_t terminal_draws{}, inline_draws{}, zero_draws{};
    std::shared_ptr<::ps5::live::UmaTransaction> direct_flip{};
};

// Only the compatibility launcher and historical offline captures need
// compensation for a legacy CPU that could lose nonzero clear colors.
enum class ColorWritePolicy { guest, legacy_lighting };

// Serial, synchronous replay. Each call verifies and executes the current
// submission and leases its bytes after successful Metal completion.
class PersistentOrderedReplay {
    struct State;
    std::unique_ptr<State> state;

public:
    using ResolveDraw = std::function<OrderedReplayArtifact(const CommandEvent&, size_t)>;
    explicit PersistentOrderedReplay(bool optimized = false, ColorWritePolicy = ColorWritePolicy::guest);
    ~PersistentOrderedReplay();
    OrderedReplayCompletion run(const SubmissionCapture&, const OrderedReplayInput&, const ResolveDraw&);
};
}
