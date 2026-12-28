#pragma once
#include "runtime/post_join.hpp"

#include "ps5/cpu.hpp"
#include "cpu/gpu_lease.hpp"
#include "runtime/cpu_backend.hpp"
#include "runtime/restore_checks.hpp"
#include "runtime/sampler_handoff_checks.hpp"
#include "services/audio_sink.hpp"
#include "services/pad.hpp"
#include "services/video_buffers.hpp"
#include "gpu/submission.hpp"
#include "gpu/tiled.hpp"
#include "gpu/resident_texture.hpp"
#include "ps5/loader.hpp"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <utility>

namespace ps5::services { class DirectMemory; }

namespace ps5::runtime {
struct Result;
struct SubmissionRanges;
// A trusted queue backend runs while the sole guest thread is paused.
// Resume means published. Pending requires an owned snapshot and a CPU
// write fence covering every resource and label before the guest can run.
enum class SubmissionDisposition { stop, resume, pending };
using ContinueSubmission = std::function<SubmissionDisposition(
    const Result&, cpu::Engine&, std::stop_token)>;

struct FrameCpuSlice {
    unsigned dispatches;
    std::chrono::milliseconds timeout;
};

inline constexpr FrameCpuSlice loading_slice{2'000'000, std::chrono::seconds(120)};

inline FrameCpuSlice frame_cpu_slice(FrameCpuSlice regular, std::optional<gpu::Word> extended_after,
                                     gpu::Word completed_sequence) {
    if (extended_after == completed_sequence) return loading_slice;
    return regular;
}

using ScalarTrace = std::function<void(unsigned, uint64_t, bool, float, float)>;
struct Limits {
    ScalarTrace scalar_trace{};
    unsigned max_dispatches{10000};
    std::chrono::milliseconds timeout{5000};
    std::stop_token cancel{};
    bool upload_slices{};
    bool preserve_join_time{};
    services::Pad::Source pad_input{};
    // Synchronous, borrowed snapshot. Observers must not block guest execution.
    std::function<void(const gpu::SubmissionCapture&, std::array<uint64_t, 2>)> observe_submission{};
    ContinueSubmission continue_submission{};
    bool lease_linear_inputs{};
    // Invoked after the guest SubmitDcb RET is checked. Request a clean stop by returning true.
    std::function<bool(gpu::Word)> stop_after_submission_return{};
    std::function<void(const Result&)> record_submission_attempt{};
    bool record_draw_inputs{}; // Explicit live PS5S file requests only.
    bool dynamic_agc{}; // Opt-in ABI-level AGC dispatch; standard mode is unchanged.
    Backend backend{Backend::unicorn};
    bool headless_audio{}; // Silent NGS2 continuation after a verified live suspend.
    services::AudioSink audio_sink{};
    bool audio_enabled() const { return headless_audio || bool(audio_sink.submit); }
    bool optimize_guest_cpu{}; // Enable guarded loop batching after the first live submission.
    bool fast_live_service_ret{}; // Opt in only with the experimental realtime launch.
    bool optimize_live_capture{}; // Reuse reduction of identical, freshly captured inputs.
    bool profile_live_cpu{}; // Collect phase timings in the synchronous submission callback.
    bool interactive_loading{}; // A manual level transition can occur at any frame.
    std::optional<gpu::Word> extended_cpu_after_submission; // One verified stepped continuation.
};

// A best-effort diagnostic. The engine and allocations must still belong
// to the paused session that produced the checked register snapshot.
struct LinearTextureUpload {
    gpu::BufferRange range;
    uint64_t row_bytes;
};

struct LinearSampledBacking {
    std::array<gpu::Word, 8> descriptor;
    gpu::Resource resource;
    std::optional<cpu::GpuLease> lease{};

    std::span<const uint8_t> payload() const {
        if (lease) return {lease->data(), lease->size};
        return resource.bytes;
    }
};

struct TiledAttachmentBacking {
    gpu::TiledSurface surface;
    std::vector<uint8_t> bytes;
    std::shared_ptr<const gpu::ResidentTexture> resident{};

    std::span<const uint8_t> snapshot(std::vector<uint8_t>& scratch) const {
        if (!resident) return bytes;
        scratch.resize(surface.size);
        resident->materialize(scratch);
        return scratch;
    }
};

struct DrawInputRecording {
    std::vector<LinearSampledBacking> sampled_backings;
    std::vector<TiledAttachmentBacking> initial_attachments;
    std::optional<gpu::SubmissionCapture> enriched;
    std::optional<gpu::Error> backing_error;
    const char* reason{"unverified_dcb"};
    // Diagnostic-only identities. No session pointer escapes to the worker.
    struct Mapping { uint64_t base, size, generation; };
    std::vector<Mapping> output_mappings;
    bool lease_linear_inputs{};
    void stage(cpu::Engine&, const services::DirectMemory&, const gpu::SubmissionCapture&,
               uint64_t dcb_top, bool registered) noexcept;
};

// Capture has one mutable writer. Only after the writer is done may copies
// of Result share this submission's immutable inputs with a deferred worker.
// Unfrozen records retain value semantics. reset/emplace never mutate a
// published snapshot, even when the worker holds the last other reference.
class DrawInputSnapshot {
    std::optional<DrawInputRecording> local;
    std::shared_ptr<const DrawInputRecording> frozen;
public:
    DrawInputRecording& emplace() {
        frozen.reset();
        return local.emplace();
    }
    void reset() {
        local.reset();
        frozen.reset();
    }
    void freeze() {
        if (!local) return;
        frozen = std::make_shared<const DrawInputRecording>(std::move(*local));
        local.reset();
    }
    explicit operator bool() const { return local || frozen; }
    const DrawInputRecording& operator*() const { return local ? *local : *frozen; }
    const DrawInputRecording* operator->() const {
        return local ? &*local : frozen.get();
    }
};

// Generic dynamic-frame decoding is diagnostic metadata only. The flags are
// deliberately separate from GPU execution, completion, and presentation.
struct DynamicFrameMetadata {
    gpu::Word queue_id{};
    gpu::Word sequence{};
    std::optional<gpu::FrameCommands> frame;
    std::size_t draws{};
    std::size_t dispatches{};
    std::size_t events{};
    bool decoded{};
    const char* geometry_reason{};
    const char* first_draw_scalar_reason{};
    const char* fragment_phase_prefix_reason{};
    const char* frame_descriptor_reason{};
    std::optional<std::size_t> frame_descriptor_ranges;
    bool accepted{};
    bool completed{};
    bool rendered{};
    bool presented{};
    const char* reason{};
};

DynamicFrameMetadata decode_dynamic_frame_metadata(const gpu::SubmissionCapture&);
DynamicFrameMetadata route_dynamic_frame_metadata(const gpu::SubmissionCapture&, bool verified,
                                                  const char* authority_reason,
                                                  const char* geometry_reason);

struct LiveCpuTiming {
    // Present from the second submission onward. Excludes consumer work.
    std::optional<uint64_t> guest_and_services_us;
    // Absent when the owner measures only the inclusive runtime bound.
    std::optional<uint64_t> unicorn_us;
    unsigned dispatches{};
    unsigned fast_service_returns{};
    uint64_t capture_us{}, snapshot_us{}, provenance_us{}, geometry_us{}, first_draw_us{};
    uint64_t descriptor_us{}, sampled_backings_us{}, draw_inputs_us{}, metadata_us{};
};

struct Result {
    bool executed{};
    bool in_initializer{};
    bool init_env_returned{};
    bool main_entered{}, game_intent_returned{};
    unsigned main_services{}, extra_fills{}, continued_libc_calls{}, verified_releases{};
    unsigned decoded_streams{}, joined_workers{};
    unsigned continued_texture_calls{}, continued_texture_rows{}, continued_texture_uploads{}, created_pixel_shaders{}, continued_shader_calls{}, continued_platform_calls{};
    unsigned headless_audio_calls{};
    unsigned pad_feedback_calls{};
    std::optional<uint64_t> allocation, ngs2_handle;
    std::optional<uint64_t> sampler_handle;
    bool mastering_queried{};
    std::optional<uint64_t> mastering_handle;
    bool reverb_queried{};
    std::optional<uint64_t> reverb_handle;
    bool rack_info_returned{};
    bool voice_playing{};
    std::optional<uint32_t> thread_status;
    bool agc_initialized{};
    bool video_buffers_registered{};
    bool uds_registered{};
    bool save_data_initialized{}, common_initialized{}, save_dialog_initialized{}, save_dialog_loaded{};
    unsigned play_events{};
    unsigned voice_returns{}, voice_controls{};
    bool sampler_queried{}, submixer_queried{};
    std::optional<uint64_t> submixer_handle;
    bool ngs2_loaded{}, ngs2_queried{};
    bool pad_initialized{}, pad_info_returned{}, copied{};
    std::optional<uint32_t> initial_user, pad_handle;
    std::optional<uint64_t> slot;
    std::optional<uint32_t> video_out_handle, user_service_priority;
    bool dt_init_entered{}, dt_init_returned{};
    unsigned constructors_returned{}, constructor_services{};
    unsigned atexit_returns{}, callbacks_returned{};
    std::string stage{"preflight"}, module, target, reason;
    unsigned dispatches{}, execution_slices{}, submissions_returned{}, frame_budget_renewals{};
    PostJoinTiming post_join{};
    cpu::Exit exit{cpu::Reason::stopped, {}, {}};
    uint64_t elapsed_us{}, frame_counter_delta{}, gpu_backend_us{};
    // Selected function at a service boundary, required import at an unresolved call.
    std::optional<loader::SymbolIdentity> target_identity;
    std::optional<uint64_t> return_pc, caller_word;
    struct ServiceCheckpoint {
        unsigned preceding_submission{};
        std::array<uint64_t, 4> caller_returns{};
        std::optional<uint32_t> save_mount_mode;
        std::optional<std::array<uint32_t, 4>> voice_command;
    };
    std::optional<ServiceCheckpoint> service_checkpoint;
    std::optional<std::array<uint32_t, 2>> continuing_save_mount_result;
    std::optional<gpu::SubmissionCapture> submission;
    std::optional<DynamicFrameMetadata> dynamic_frame;
    std::optional<LiveCpuTiming> live_cpu_timing;
    std::optional<gpu::Error> graphics_error;
    DrawInputSnapshot draw_inputs;
    std::optional<services::VideoBuffers::Registration> submission_registration;
    std::optional<gpu::Word> submission_suspend_after;
    const char* pixel_writer_rejection{};
    const char* event_caller_rejection{};
    std::optional<SamplerHandoffChecks> sampler_handoff{};
    std::optional<PostSamplerCopyChecks> post_sampler_copy{};
    const char* uc_copy_contract{};
    RestoreChecks restore_checks{};

    void clear_submission() {
        submission.reset();
        submission_registration.reset();
        submission_suspend_after.reset();
        dynamic_frame.reset();
        graphics_error.reset();
        draw_inputs.reset();
    }

    void snapshot_attempt(cpu::GuestMemory&, gpu::Origin, gpu::Address pc, gpu::Word sequence,
                          const SubmissionRanges&);

    // Observers borrow the same original snapshot passed to submit_snapshot.
    void notify_submission(const Limits&, std::array<uint64_t, 2> addresses) const noexcept;

    // Execution, diagnostics and verification always use submission.
    const auto& submission_for_file() const {
        return draw_inputs && draw_inputs->enriched ? draw_inputs->enriched : submission;
    }
};

void publish_dynamic_frame_metadata(Result&, const gpu::SubmissionCapture&, bool verified,
                                    const char* authority_reason,
                                    const char* geometry_reason,
                                    const gpu::FrameCommands* paused_frame = nullptr);

struct PreparedStartup;
// Constructors and entry share one budget. Automatic launch can start a new
// bounded slice only after a verified texture release returns.
void run_prepared(cpu::Engine&, const PreparedStartup&, Result&, Limits,
                  std::chrono::steady_clock::time_point deadline);

// Trusted generated ELF programs only. Never route external CLI inputs here.
Result run_generated(std::string entry, const loader::Reader&, const loader::LinkOptions&,
                     Limits = {});
}
