#pragma once

#include "runtime/bounded.hpp"
#include "cpu/gpu_lease.hpp"
#include "window.hpp"
#include "runtime/submission_registration.hpp"

#include <memory>
#include <stop_token>

namespace ps5::live {
class UmaTransaction;
const cpu::GpuLease& flip_lease(const UmaTransaction&);
void commit_flip(UmaTransaction&) noexcept;
}

namespace ps5::gpu { struct HostTiming; }
namespace ps5::gpu::metal { class AdmittedFrame; }

namespace ps5::runtime::live_profile {

struct RealtimeSubmission {
    const gpu::SubmissionCapture& capture;
    const services::VideoBuffers::Registration& registration;
    const gpu::FrameCommands& frame;
    const RegisteredAttachment& attachment;
    std::span<const LinearSampledBacking> sampled_backings;
    bool after_suspend;
    const Result& result;
    const gpu::metal::AdmittedFrame* admitted{};
    // Async shader jobs may outlive replay on cancellation. Share the
    // immutable deferred snapshot, never a guest memory span.
    std::shared_ptr<const Result> snapshot{};
    std::optional<cpu::GpuLease> direct_flip{};
    std::optional<cpu::GpuLease> resident_output{};
};

struct RealtimeResource {
    gpu::Address address;
    std::span<const uint8_t> bytes; // Guest layout, including tiled padding.
    std::size_t writer_offset, version;
    bool last_draw;
    std::shared_ptr<const gpu::ResidentTexture> resident{};
    size_t size() const { return resident ? resident->surface.size : bytes.size(); }
};

struct RealtimeLabel {
    gpu::Address address;
    std::size_t offset, bytes;
    uint64_t value;
    bool operator==(const RealtimeLabel&) const = default;
};

struct RealtimeCompletion {
    gpu::Word queue{}, sequence{}, flip_handle{}, flip_slot{};
    std::size_t flip_offset{}, attachment_writer_offset{};
    gpu::TiledSurface surface{};
    std::vector<RealtimeResource> resources;
    std::vector<RealtimeLabel> labels;
    std::span<const uint8_t> rgba; // Actual packed Metal readback of surface.
    // Keeps resource and pixel spans valid through retirement and observation.
    std::shared_ptr<const void> byte_storage;
    uint64_t plan_us{}, encode_us{}, wait_us{}, readback_us{};
    uint64_t gpu_us{}; // Command-buffer execution time when available.
    uint64_t gpu_commit_ns{}, gpu_complete_ns{}; // Host steady clock.
    uint64_t prefix_encode_us{}, gpu_overlap_us{};
    bool split{};
    uint64_t terminal_draws{}, inline_draws{}, zero_draws{};
    DisplayFrame display{};
    uint64_t shader_wait_us{};
    std::shared_ptr<const gpu::HostTiming> host_timing{};
    std::shared_ptr<::ps5::live::UmaTransaction> direct_flip{};
};

// A scoped session owns the guest journal and flip ticket. Commit them
// synchronously before publishing persistent shader hits or frame success.
using SessionCommit = std::function<void(const RealtimeCompletion&)>;
using SessionRender = std::function<RealtimeCompletion(const RealtimeSubmission&, const cpu::Engine&,
                                                       std::stop_token, const SessionCommit&)>;
void validate_session_completion(const RealtimeSubmission&, const RealtimeCompletion&, const cpu::Engine&);

// Called on a serial worker. The submission and its bytes remain valid until
// this function returns. Return only after Metal has completed successfully.
using RealtimePrepare = std::function<void(const RealtimeSubmission&, std::stop_token)>;
using RealtimeRender = std::function<RealtimeCompletion(const RealtimeSubmission&, std::stop_token)>;

struct RealtimeFrameTiming {
    gpu::Word queue, sequence, slot;
    std::size_t flip_offset;
    uint64_t ticket, submit_ns, retire_ns;
    uint64_t renderer_us, gpu_us, guest_writes_us;
    uint64_t plan_us, encode_us, wait_us, readback_us;
    uint64_t gpu_commit_ns, gpu_complete_ns;
    uint64_t display_ticket, render_wait_ticket;
    uint64_t prefix_encode_us{}, gpu_overlap_us{};
    bool split{};
    uint64_t join_ns{};
    uint64_t terminal_draws{}, inline_draws{}, zero_draws{};
    DisplayFrame display{};
    uint64_t shader_prepare_us{}, shader_wait_us{};
    std::shared_ptr<const gpu::HostTiming> host_timing{};
};
using RealtimeFrameObserver = std::function<void(const RealtimeFrameTiming&, std::span<const uint8_t>, const Result&)>;

// The guest thread enqueues at most one owned submission. In cross-frame
// mode the next guest slice runs behind a write fence until retirement.
class RealtimeProgression {
    struct State;
    std::shared_ptr<State> state;

public:
    explicit RealtimeProgression(RealtimeRender, RealtimeFrameObserver = {}, RealtimePrepare = {});
    ~RealtimeProgression();
    SubmissionDisposition submit(const Result&, cpu::Engine&, std::stop_token, bool defer = false);
};

}
