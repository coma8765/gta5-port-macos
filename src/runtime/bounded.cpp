#ifdef PS5_ARM_OUTER_CLOCK
#include "cpu/cold_trace.hpp"
#endif
#include <cinttypes>
#include "runtime/bounded.hpp"
#include "runtime/uma_capture.hpp"
#ifdef PS5_ARM_CAPTURE_REFRESH
#include "cpu/arm_capture_refresh.hpp"
#endif
#ifdef PS5_ARM_OUTER_CLOCK
#include "runtime/outer_clock.hpp"
#endif
#include "runtime/generated_startup.hpp"
#include "runtime/session.hpp"
#include "runtime/agc_buffers.hpp"
#include "runtime/agc_submit.hpp"
#include "runtime/agc_attachment_capture.hpp"
#include "runtime/agc_draw_inputs.hpp"
#include "runtime/agc_first_draw_inputs.hpp"
#include "runtime/agc_fragment_storage.hpp"
#include "runtime/startup.hpp"
#include "runtime/agc_linear_upload_capture.hpp"
#include "services/mount.hpp"

#ifdef PS5_ARM_PROFILE_AFTER
// Only the CPU adapter is instrumented. The profile interface header
// substitutes no-ops for callers in uninstrumented translation units.
extern "C" void __llvm_profile_reset_counters();
extern "C" int __llvm_profile_dump();
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

#ifdef PS5_PRIVATE_SMEM_COLLECTOR
#include "smem_live_wrapper.hpp"
#elif defined(PS5_SOURCE_SMEM_COLLECTOR)
#include "runtime/smem_contract.hpp"
#endif

namespace ps5::runtime {
namespace {
using Clock = std::chrono::steady_clock;

uint64_t elapsed_microseconds(Clock::duration duration) {
    return std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
}

class CaptureTimer {
    uint64_t* elapsed;
    Clock::time_point started;

public:
    CaptureTimer(LiveCpuTiming* timing, uint64_t LiveCpuTiming::*field)
        : elapsed(timing ? &(timing->*field) : nullptr),
          started(elapsed ? Clock::now() : Clock::time_point{}) {}
    ~CaptureTimer() {
        if (elapsed) *elapsed = elapsed_microseconds(Clock::now() - started);
    }
};

DynamicFrameMetadata decode_dynamic_frame_metadata(const gpu::SubmissionCapture& capture,
                                                  const gpu::FrameCommands* paused_frame) {
    DynamicFrameMetadata result{.queue_id = capture.queue_id, .sequence = capture.sequence};
    gpu::validate_submission(capture, gpu::runtime_layout(capture.origin));
    auto frame = paused_frame ? *paused_frame : gpu::draw_detail::reduce_draw_frame(capture);
    for (const auto& event : frame.events) {
        if (const auto* command = std::get_if<gpu::CommandEvent>(&event)) {
            if (command->kind == gpu::CommandKind::draw) ++result.draws;
            if (command->kind == gpu::CommandKind::dispatch) ++result.dispatches;
        }
    }
    result.events = frame.events.size();
    result.frame = std::move(frame);
    result.decoded = true;
    result.reason = nullptr;
    // Metadata decoding never asserts GPU acceptance, completion, or display.
    result.accepted = result.rendered = result.presented = false;
    return result;
}

DynamicFrameMetadata route_dynamic_frame_metadata(const gpu::SubmissionCapture& capture,
                                                  bool verified,
                                                  const char* authority_reason,
                                                  const char* geometry_reason,
                                                  const gpu::FrameCommands* paused_frame) {
    DynamicFrameMetadata result{.queue_id = capture.queue_id, .sequence = capture.sequence};
    result.geometry_reason = geometry_reason;
    if (!verified) {
        result.reason = authority_reason;
        return result;
    }
    result = decode_dynamic_frame_metadata(capture, paused_frame);
    result.geometry_reason = geometry_reason;
    return result;
}

}

DynamicFrameMetadata decode_dynamic_frame_metadata(const gpu::SubmissionCapture& capture) {
    return decode_dynamic_frame_metadata(capture, nullptr);
}

DynamicFrameMetadata route_dynamic_frame_metadata(const gpu::SubmissionCapture& capture,
                                                  bool verified,
                                                  const char* authority_reason,
                                                  const char* geometry_reason) {
    return route_dynamic_frame_metadata(capture, verified, authority_reason, geometry_reason, nullptr);
}

void Result::notify_submission(const Limits& limits, std::array<uint64_t, 2> addresses) const noexcept {
    if (!submission || !limits.observe_submission) return;
    try {
        limits.observe_submission(*submission, addresses);
    } catch (...) {
        // Host output failure cannot replace the guest decode result.
    }
}

void publish_dynamic_frame_metadata(Result& result, const gpu::SubmissionCapture& capture,
                                    bool verified, const char* authority_reason,
                                    const char* geometry_reason,
                                    const gpu::FrameCommands* paused_frame) {
    result.dynamic_frame.reset();
    result.graphics_error.reset();
    try {
        result.dynamic_frame = route_dynamic_frame_metadata(
            capture, verified, authority_reason, geometry_reason, paused_frame);
    } catch (const gpu::Error& error) {
        result.graphics_error = error;
        DynamicFrameMetadata failed{.queue_id = capture.queue_id,
                                    .sequence = capture.sequence,
                                    .geometry_reason = geometry_reason,
                                    .reason = error.reason};
        result.dynamic_frame = std::move(failed);
    } catch (...) {
        DynamicFrameMetadata failed{.queue_id = capture.queue_id,
                                    .sequence = capture.sequence,
                                    .geometry_reason = geometry_reason,
                                    .reason = "dynamic_frame_decode_failed"};
        result.dynamic_frame = std::move(failed);
    }
}

void DrawInputRecording::stage(cpu::Engine& engine, const services::DirectMemory& memory,
                               const gpu::SubmissionCapture& source, uint64_t dcb_top, bool registered) noexcept {
    enriched.reset();
    if (!registered) {
        reason = "missing_registered_resources";
        return;
    }
    try {
        enriched = capture_agc_draw_inputs(engine, memory, source, dcb_top);
        reason = nullptr;
    } catch (const gpu::Error& error) {
        // Only retain the static error code, never fault addresses or data.
        reason = error.reason;
    } catch (...) {
        // Optional file staging must not replace the graphics outcome,
        // including when the diagnostic copy cannot be allocated.
        reason = "draw_input_capture_failed";
    }
}

const gpu::FrameCommands* DynamicFrameCache::find(const gpu::SubmissionCapture& capture) const {
    for (const auto& entry : entries) {
        if (entry && entry->commands == capture.commands && entry->resources == capture.resources)
            return &entry->frame;
    }
    return nullptr;
}

void DynamicFrameCache::remember(const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame) {
    constexpr std::size_t max_key_bytes = 512 * 1024;
    constexpr std::size_t max_cached_events = 256;
    std::size_t bytes = capture.commands.words.size() * sizeof(gpu::Word);
    if (bytes > max_key_bytes || frame.events.size() > max_cached_events) return;
    for (const auto& resource : capture.resources) {
        if (resource.bytes.size() > max_key_bytes - bytes) return;
        bytes += resource.bytes.size();
    }
    try {
        entries[next] = Entry{capture.commands, capture.resources, frame};
        next = (next + 1) % entries.size();
    } catch (const std::bad_alloc&) {
        // Retaining the optimization is optional.
    }
}

// Capture only the active guest DCB. A failed resource lookup leaves the
// command words available for diagnosis. No command execution is implied.
DynamicCaptureStatus capture_dynamic_draw_resources(cpu::Engine& engine,
        const services::DirectMemory& direct_memory, const services::Shader& shaders,
        gpu::SubmissionCapture& capture, const DynamicAgcState& dynamic_agc_state,
        DrawInputRecording* recording, bool after_suspend,
        std::optional<LinearTextureUpload> linear_upload, LiveCpuTiming* timing, bool optimize_capture,
        DynamicFrameCache* frame_cache) {
    DynamicCaptureStatus status{};
    // Reduction owns immutable register values from the captured DCB and
    // indirect tables. Later stages validate disjoint additions to that
    // snapshot. The phase-prefix substitution also excludes all DCB bytes.
    // The optional cache stores only the reduction, keyed by the complete
    // immutable inputs captured again by provenance at this boundary.
    auto* paused_frame = optimize_capture ? &status.paused_frame : nullptr;
#if defined(PS5_PRIVATE_SMEM_COLLECTOR) || defined(PS5_SOURCE_SMEM_COLLECTOR)
    const bool full_frame_capture = recording != nullptr;
#else
    constexpr bool full_frame_capture = false;
#endif
    status.attempted = true;
    DynamicVertexAuthority authority{};
    const bool has_provenance = [&] {
        CaptureTimer timer(timing, &LiveCpuTiming::provenance_us);
        return capture_dynamic_submission(engine, direct_memory, shaders, capture,
                                          dynamic_agc_state, &authority, optimize_capture);
    }();
    if (has_provenance && uma::tracing()) {
        uma::read(direct_memory, capture, "commands", capture.commands.address,
                  {reinterpret_cast<const uint8_t*>(capture.commands.words.data()),
                   capture.commands.words.size() * sizeof(gpu::Word)});
        for (const auto& r : capture.resources)
            uma::read(direct_memory, capture, "provenance", r.address, r.bytes);
    }
    if (!has_provenance) {
        if (recording) recording->reason = "unverified_dynamic_provenance";
        status.authority_reason = "unverified_dynamic_provenance";
        return status;
    }
#ifdef PS5_SOURCE_SMEM_COLLECTOR
    // Geometry and scalar enrichment only append to this protected prefix.
    const auto provenance_resources = capture.resources.size();
#endif
#ifdef PS5_ARM_CAPTURE_REFRESH
    cpu::CaptureRefresh refresh(timing && cpu::arm_native_service_timing(engine)
        ? std::getenv("PS5_EXPERIMENT_ARM_CAPTURE_REFRESH") : nullptr);
#endif
    bool geometry_arithmetic_unavailable = false;
    const char* geometry_reason = nullptr;
    try {
        auto geometry = [&] {
            CaptureTimer timer(timing, &LiveCpuTiming::geometry_us);
#ifdef PS5_ARM_CAPTURE_REFRESH
            cpu::CaptureRefresh::Phase measured(cpu::CaptureRefresh::geometry);
#endif
            const auto* cached_frame = paused_frame && frame_cache ? frame_cache->find(capture) : nullptr;
            if (cached_frame) *paused_frame = *cached_frame;
            auto staged = capture_agc_geometry_inputs(engine, direct_memory, capture,
                                                      authority.top, authority, optimize_capture, paused_frame);
            if (paused_frame && *paused_frame && frame_cache && !cached_frame)
                frame_cache->remember(capture, **paused_frame);
            return staged;
        }();
        capture = std::move(geometry.capture);
        // Scalar enrichment is independent of primitive arithmetic. Preserve
        // any successful scalar snapshot even when dimensions/viewport are
        // not renderable, but never run the full capture in that case.
        auto first = [&] {
            CaptureTimer timer(timing, &LiveCpuTiming::first_draw_us);
#ifdef PS5_ARM_CAPTURE_REFRESH
            cpu::CaptureRefresh::Phase measured(cpu::CaptureRefresh::first);
#endif
            return capture_agc_first_draw_inputs(
                engine, direct_memory, capture, authority.top, dynamic_agc_state, authority, full_frame_capture,
                after_suspend ? gpu::WindowOffset::verified_reset_zero : gpu::WindowOffset::unknown,
                optimize_capture, paused_frame);
        }();
        if (!first.failure) capture = std::move(first.capture);
        else status.first_draw_scalar_reason = first.failure->reason;
        if (first.prefix_failure)
            status.fragment_phase_prefix_reason = first.prefix_failure->reason;
        if (geometry.primitive_failure) {
            geometry_arithmetic_unavailable = true;
            geometry_reason = geometry.primitive_failure->reason;
            if (recording) {
                recording->enriched.reset();
                recording->reason = geometry_reason;
            }
        }
    } catch (const gpu::Error& error) {
        if (recording) recording->reason = error.reason;
        status.authority_reason = error.reason;
        return status;
    } catch (...) {
        if (recording) recording->reason = "geometry_capture_failed";
        status.authority_reason = "geometry_capture_failed";
        return status;
    }
    if (geometry_arithmetic_unavailable) {
        status.geometry_reason = geometry_reason;
    }
    status.verified = true;
#if defined(PS5_PRIVATE_SMEM_COLLECTOR) || defined(PS5_SOURCE_SMEM_COLLECTOR)
    if (recording) {
        CaptureTimer timer(timing, &LiveCpuTiming::descriptor_us);
#ifdef PS5_ARM_CAPTURE_REFRESH
        cpu::CaptureRefresh::Phase measured(cpu::CaptureRefresh::descriptors);
#endif
        try {
#ifdef PS5_SOURCE_SMEM_COLLECTOR
            auto collected = smem::collect(engine, direct_memory, capture, dynamic_agc_state,
                                           authority, provenance_resources);
            status.frame_descriptor_ranges = collected.range_count;
#else
            auto collected = paused_frame
                ? anyps5::smem::stage_live_smem_with_frame(
                    engine, direct_memory, capture, dynamic_agc_state, authority, &**paused_frame)
                : anyps5::smem::stage_live_smem(engine, direct_memory, capture, dynamic_agc_state, authority);
            gpu::validate_submission(collected.capture, gpu::runtime_layout(collected.capture.origin));
            status.frame_descriptor_ranges = collected.ranges.ranges.size();
#endif
            capture = std::move(collected.capture);
        } catch (const gpu::Error& error) {
            status.frame_descriptor_reason = error.reason;
#ifdef PS5_PRIVATE_SMEM_COLLECTOR
        } catch (const anyps5::smem::CollectorError& error) {
            using enum anyps5::smem::Failure;
            switch (error.reason) {
            case invalid_authority: status.frame_descriptor_reason = "smem_invalid_authority"; break;
            case command_mismatch: status.frame_descriptor_reason = "smem_command_mismatch"; break;
            case protected_overlap: status.frame_descriptor_reason = "smem_protected_overlap"; break;
            case invalid_range: status.frame_descriptor_reason = "smem_invalid_range"; break;
            case budget: status.frame_descriptor_reason = "smem_budget"; break;
            }
        } catch (const std::runtime_error& error) {
            constexpr std::array reasons{
                "invalid_fill_extent", "invalid_frame_shape", "missing_fragment_user_count",
                "missing_fragment_user_word", "fragment_entry_outside_code", "missing_resource",
                "unaligned_code", "smem_range_not_visible", "smem_range_unreadable",
                "planner_branch_target", "planner_budget", "planner_code_budget",
                "planner_instruction_budget", "planner_work_budget", "invalid_interval"};
            const auto match = std::ranges::find(reasons, std::string_view(error.what()));
            status.frame_descriptor_reason = match == reasons.end()
                ? "full_frame_descriptor_capture_failed" : *match;
#endif
        } catch (...) {
            status.frame_descriptor_reason = "full_frame_descriptor_capture_failed";
        }
    }
#endif
    const auto* reuse_option = optimize_capture ? std::getenv("PS5_CAPTURE_REUSE") : nullptr;
    auto* reuse_frame = reuse_option && std::string_view(reuse_option) == "1" && paused_frame && *paused_frame
        ? paused_frame : nullptr;
    if (recording && (linear_upload || after_suspend)) {
        CaptureTimer timer(timing, &LiveCpuTiming::sampled_backings_us);
#ifdef PS5_ARM_CAPTURE_REFRESH
        cpu::CaptureRefresh::Phase measured(cpu::CaptureRefresh::backings);
#endif
        try {
            // Sampling needs the event stream only. Keep the publication
            // path independent and retain validation of the enriched capture.
            std::optional<gpu::FrameCommands> owned;
            if (reuse_frame)
                gpu::validate_submission(capture, gpu::runtime_layout(capture.origin));
            else
                owned = decode_dynamic_frame_metadata(capture, paused_frame ? &**paused_frame : nullptr).frame;
            const auto& frame = reuse_frame ? *reuse_frame : owned;
            if (!frame) throw gpu::Error{"missing_linear_upload_frame", 0};
            if (after_suspend) {
                if (optimize_capture)
                    recording->initial_attachments = capture_tiled_attachment_loads(
                        engine, direct_memory, capture, *frame, authority);
                recording->sampled_backings = capture_linear_sampled_backings(
                    engine, direct_memory, capture, *frame, linear_upload,
                    {authority.bottom, authority.top - authority.bottom}, recording->lease_linear_inputs);
            } else if (linear_upload) {
                auto initial = capture_linear_upload(engine, direct_memory, capture, *frame, *linear_upload, {},
                                                     recording->lease_linear_inputs);
                if (initial) recording->sampled_backings.push_back(std::move(*initial));
            }
        } catch (const gpu::Error& error) {
            status.verified = false;
            status.authority_reason = error.reason;
            recording->reason = error.reason;
            recording->backing_error = error;
            return status;
        }
        if (uma::tracing()) {
            for (const auto& b : recording->sampled_backings) {
                if (const auto& l = b.lease)
                    std::fprintf(stderr, "UMA_LEASE\t%u\tsampled_linear\t%" PRIu64 "\t%" PRIu64
                                 "\t%" PRIu64 "\t%" PRIu64 "\n", capture.sequence, l->generation,
                                 l->address - l->offset, l->offset, l->size);
                else uma::read(direct_memory, capture, "sampled_linear", b.resource.address, b.resource.bytes);
            }
            for (const auto& b : recording->initial_attachments)
                if (!b.resident) uma::read(direct_memory, capture, "attachment_tiled", b.surface.address, b.bytes);
        }
        if (status.first_draw_scalar_reason &&
            std::string_view(status.first_draw_scalar_reason) == "unsupported_tiled_image" &&
            !recording->sampled_backings.empty()) {
            std::vector<gpu::CapturedLinearImage> images;
            for (const auto& backing : recording->sampled_backings)
                images.push_back({backing.descriptor, {backing.resource.address, backing.payload().size()}});
            auto first = capture_agc_first_draw_inputs(engine, direct_memory, capture, authority.top,
                dynamic_agc_state, authority, full_frame_capture,
                after_suspend ? gpu::WindowOffset::verified_reset_zero : gpu::WindowOffset::unknown,
                optimize_capture, paused_frame, images);
            if (!first.failure) {
                capture = std::move(first.capture);
                status.first_draw_scalar_reason = nullptr;
                status.fragment_phase_prefix_reason = first.prefix_failure ? first.prefix_failure->reason : nullptr;
            } else status.first_draw_scalar_reason = first.failure->reason;
        }
    }
    if (recording && !geometry_arithmetic_unavailable) {
        CaptureTimer timer(timing, &LiveCpuTiming::draw_inputs_us);
#ifdef PS5_ARM_CAPTURE_REFRESH
        cpu::CaptureRefresh::Phase measured(cpu::CaptureRefresh::draws);
#endif
        try {
            recording->enriched = capture_agc_draw_inputs(
                engine, direct_memory, capture, authority.top, gpu::FramePolicy::generic, &authority,
                paused_frame);
            recording->reason = nullptr;
        } catch (const gpu::Error& error) {
            recording->reason = error.reason;
        } catch (...) {
            recording->reason = "draw_input_capture_failed";
        }
        if (!recording->enriched && full_frame_capture) {
            try {
                recording->enriched = capture_fragment_storage_prefixes(
                    engine, direct_memory, capture, dynamic_agc_state, authority, reuse_frame);
                if (recording->enriched) recording->reason = nullptr;
            } catch (const gpu::Error& error) {
                recording->reason = error.reason;
            } catch (...) {
                recording->reason = "fragment_storage_capture_failed";
            }
        }
    }
#ifdef PS5_ARM_CAPTURE_REFRESH
    refresh.report(capture.sequence);
#endif
    return status;
}

DynamicCaptureStatus Session::capture_register_resources(gpu::SubmissionCapture& capture,
                                                         DrawInputRecording* recording,
                                                         LiveCpuTiming* timing, bool optimize_capture) {
    if (dynamic_agc && dynamic_agc_state.capture_active())
        return capture_dynamic_draw_resources(engine, direct_memory, shaders, capture,
                                              dynamic_agc_state, recording,
                                              capture.sequence > 1 && prior_suspend() == capture.sequence - 1,
                                              linear_upload, timing, optimize_capture, &dynamic_frame_cache);
    const bool registered = PausedRegisterCapture{engine, command_buffer, command_base, published_draws, vertex_capture,
                          shaders, direct_memory}.append(capture, recording);
    return {.verified = registered, .authority_reason = "missing_registered_resources"};
}

bool PausedRegisterCapture::append(gpu::SubmissionCapture& capture, DrawInputRecording* recording) const {
    if (capture.origin != gpu::Origin::live || !command_buffer || capture.commands.address != command_base)
        return false;
    std::array<uint64_t, 4> descriptor{};
    if (engine.memory().read(command_buffer,
            {reinterpret_cast<uint8_t*>(descriptor.data()), sizeof(descriptor)}) != cpu::CopyResult::ok)
        return false;
    // The submit call may follow the last draw without another checked callback.
    if (!published_draws.ready(engine, command_base) || !vertex_capture.pixels_retained(engine)) return false;
    const auto [bottom, top, up, down] = descriptor;
    if (bottom != command_base || bottom >= top || top - bottom != 4 * 1024 * 1024 ||
        up < bottom || up > down || down > top || top - down < 3 * 4096 ||
        up - bottom != capture.commands.words.size() * sizeof(gpu::Word)) return false;
    auto submitted = [&](const StreamDispatch& dispatch) {
        return dispatch.submitted(command_buffer, bottom, up);
    };
    if ((published_draws.compute.packet && !submitted(published_draws.compute)) ||
        !std::ranges::all_of(published_draws.completed_cycles, submitted) ||
        !published_draws.pixels_submitted(engine, command_buffer, bottom, capture.commands.words)) return false;
    const bool registered = capture_agc_resources(engine, shaders, capture, down, top);
    vertex_capture.append(engine, direct_memory, capture, down, top);
    if (recording) recording->stage(engine, direct_memory, capture, top, registered);
    return registered;
}

namespace {
void boundary(cpu::Engine& engine, const PreparedStartup& startup, Result& result) {
    // Session checked both the single-byte INT3 and the saved resume PC.
    // Capture the guest CALL return PC and first caller word without resuming.
    const auto& binding = *startup.targets.at(result.exit.trap_pc);
    result.stage = "boundary";
    result.module = binding.module;
    result.target = binding.symbol;
    result.slot = binding.target;
    result.target_identity = binding.deferred ? binding.required : binding.selected->identity;
    result.reason = binding.deferred ? "unresolved_call" : "service_boundary";
    std::array<uint8_t, 8> bytes;
    auto rsp = result.exit.state.rsp;
    if (engine.memory().read(rsp, bytes) == cpu::CopyResult::ok)
        result.return_pc = std::bit_cast<uint64_t>(bytes);
    if (rsp <= UINT64_MAX - 8 &&
        engine.memory().read(rsp + 8, bytes) == cpu::CopyResult::ok)
        result.caller_word = std::bit_cast<uint64_t>(bytes);
}

void terminal_service_checkpoint(cpu::Engine& engine, const PreparedStartup& startup, Result& result) {
    if (!startup.dt_init || !result.submissions_returned) return;
    const auto& regs = result.exit.state;
    const auto& init = *startup.dt_init;
    auto& checkpoint = result.service_checkpoint.emplace();
    checkpoint.preceding_submission = result.submissions_returned;
    auto frame = regs.rbp;
    for (auto& caller : checkpoint.caller_returns) {
        if (frame < regs.rsp || (frame & 7) || frame > startup.entry.rsp || startup.entry.rsp - frame < 16)
            break;
        std::array<uint8_t, 16> bytes{};
        if (engine.memory().read(frame, bytes) != cpu::CopyResult::ok) break;
        const auto [parent, ret] = std::bit_cast<std::array<uint64_t, 2>>(bytes);
        if (ret < init.text_begin || ret >= init.text_end) break;
        caller = ret;
        if (parent <= frame) break;
        frame = parent;
    }
    const auto trap = result.exit.trap_pc;
    if (services::ngs2_voice_run_binding(*startup.targets.at(trap), trap) &&
        regs.rdx == 1 && regs.rsi && regs.rsi <= UINT64_MAX - 15) {
        std::array<uint8_t, 16> command{};
        if (engine.memory().read(regs.rsi, command) == cpu::CopyResult::ok)
            checkpoint.voice_command = std::bit_cast<std::array<uint32_t, 4>>(command);
    }
    if (services::save_mount_binding(*startup.targets.at(trap), trap) && regs.rdi && regs.rdi <= UINT64_MAX - 36) {
        std::array<uint8_t, 4> mode{};
        if (engine.memory().read(regs.rdi + 32, mode) == cpu::CopyResult::ok)
            checkpoint.save_mount_mode = std::bit_cast<uint32_t>(mode);
    }
}

// Qualification hands the entry context to the register probe. Bounded
// execution continues with the same traps, deadline and remaining budget.
std::optional<unsigned> launch(cpu::Engine& engine, const PreparedStartup& startup,
                               Result& result, Limits limits, Clock::time_point deadline,
                               bool handoff) {
    std::atomic_bool stop_requested{};
    std::stop_callback cancel(limits.cancel, [&] {
        stop_requested = true;
        engine.cancel();
    });
    std::vector<Trap> traps;
    for (const auto& [pc, binding] : startup.targets) traps.push_back({pc, pc + 1});

    auto capture_at_boundary = [&](Session& session, gpu::Word sequence) {
        result.clear_submission();
        const auto& site = startup.graphics;
        if (!site || result.in_initializer || result.exit.reason != cpu::Reason::service ||
            result.exit.trap_pc != site->trap_pc || result.return_pc != site->return_pc ||
            startup.targets.at(site->trap_pc) != site->binding || !site->ranges) return;
        result.stage = "graphics_submission";
        if (limits.cancel.stop_requested() || session.deadline_expired()) {
            result.reason = limits.cancel.stop_requested() ? "cancelled" : "deadline";
            return;
        }
        auto* timing = result.live_cpu_timing ? &*result.live_cpu_timing : nullptr;
        CaptureTimer capture_timer(timing, &LiveCpuTiming::capture_us);
        try {
            const bool agc = startup.origin == gpu::Origin::live &&
                submit_dcb_binding(*site->binding, site->trap_pc);
            const auto descriptor = result.exit.state.rdi;
            uint64_t begin{};
            auto staged = [&] {
                CaptureTimer timer(timing, &LiveCpuTiming::snapshot_us);
                if (session.draw_timeline) begin = DrawTimeline::now();
                const auto ranges = site->ranges(result.exit.state);
                if (agc)
                    return snapshot_agc_submission(engine, site->trap_pc, sequence, ranges, descriptor,
                                                   session.submission_mappings(), session.agc_initialized());
                return snapshot_submission(engine.memory(), startup.origin, site->trap_pc, sequence, ranges);
            }();
            std::optional<DrawInputRecording> inputs;
            if (limits.record_draw_inputs && startup.origin == gpu::Origin::live)
                inputs.emplace().lease_linear_inputs = limits.lease_linear_inputs;
            const auto dynamic_status = session.capture_register_resources(
                staged, inputs ? &*inputs : nullptr, timing, limits.optimize_live_capture);
            if ((agc || dynamic_status.attempted) && !dynamic_status.verified) {
                result.reason = dynamic_status.authority_reason;
                return;
            }
            if (agc) validate_agc_submission(engine, staged, descriptor);
            result.submission.emplace(std::move(staged));
            if (inputs && uma::tracing())
                session.submission_mappings().visit_mappings([&](auto base, auto size, auto generation) {
                    inputs->output_mappings.push_back({base, size, generation});
                });
            if (inputs) result.draw_inputs.emplace() = std::move(*inputs);
            if (session.draw_timeline) session.report_draw_timeline(*result.submission, begin);
            if (dynamic_status.attempted) {
                CaptureTimer timer(timing, &LiveCpuTiming::metadata_us);
                publish_dynamic_frame_metadata(
                    result, *result.submission, dynamic_status.verified,
                    dynamic_status.authority_reason, dynamic_status.geometry_reason,
                    dynamic_status.paused_frame ? &*dynamic_status.paused_frame : nullptr);
                if (result.dynamic_frame) {
                    result.dynamic_frame->first_draw_scalar_reason = dynamic_status.first_draw_scalar_reason;
                    result.dynamic_frame->fragment_phase_prefix_reason = dynamic_status.fragment_phase_prefix_reason;
                    result.dynamic_frame->frame_descriptor_reason = dynamic_status.frame_descriptor_reason;
                    result.dynamic_frame->frame_descriptor_ranges = dynamic_status.frame_descriptor_ranges;
                }
            }
            const auto* registration = session.video_registration();
            if (result.draw_inputs && registration) result.submission_registration = *registration;
            if (limits.observe_submission)
                result.notify_submission(limits, registration
                    ? std::array{registration->address(0), registration->address(1)}
                    : std::array<uint64_t, 2>{});
            if (dynamic_status.attempted) {
                result.stage = "graphics_metadata";
                result.reason = result.dynamic_frame && result.dynamic_frame->decoded
                    ? "dynamic_frame_decoded"
                    : (result.dynamic_frame ? result.dynamic_frame->reason : "dynamic_frame_failed");
                return;
            }
            gpu::FrameQueue queue;
            gpu::submit_snapshot(queue, *result.submission);
            result.reason = "submission_decoded";
        } catch (const gpu::Error& error) {
            result.graphics_error = error;
            if (!result.submission && sequence) result.graphics_error->draw_index = sequence - 1;
            result.reason = error.reason;
        }
    };
    auto dispatch = [&](unsigned thread, uint64_t stop) {
        Session session(engine, std::array{thread}, 4, limits.max_dispatches - result.dispatches,
                        deadline, false, limits.dynamic_agc);
        session.bind_cancellation(stop_requested);
        if (!result.in_initializer && startup.origin == gpu::Origin::live &&
            DrawTimeline::requested(std::getenv("PS5_EXPERIMENT_DRAW_TIMELINE")))
            session.draw_timeline.emplace();
        const auto* trace = std::getenv("PS5_TRACE_SERVICES");
        if (trace && std::string_view(trace) == "1" && startup.origin == gpu::Origin::live) {
            session.trace_counts.reserve(startup.targets.size());
            for (const auto& [pc, binding] : startup.targets) {
                if (!binding) continue;
                session.trace_counts.emplace(pc, 0);
                std::fprintf(stderr, "SERVICE_IMPORT %llx %s %s\n",
                    static_cast<unsigned long long>(pc), binding->symbol.c_str(),
                    binding->deferred ? "deferred" : "bound");
            }
        }
        session.bind_pad(limits.pad_input);
        session.scalar_trace = limits.scalar_trace;
        const bool live_progression = !result.in_initializer && startup.origin == gpu::Origin::live &&
            limits.dynamic_agc && limits.continue_submission;
#ifdef PS5_ARM_OUTER_CLOCK
        const auto* host_timing = std::getenv("PS5_EXPERIMENT_ARM_HOST_TIMING");
        const bool measure_outer = live_progression && limits.profile_live_cpu && host_timing &&
            std::string_view(host_timing) == "1" && (cpu::arm_native_active(engine) || cpu::cold::trace_enabled());
        const auto* boundaries = measure_outer ? std::getenv("PS5_EXPERIMENT_ARM_OUTER_BOUNDARIES") : nullptr;
        const auto* upper = measure_outer ? std::getenv("PS5_EXPERIMENT_ARM_OUTER_UPPER") : nullptr;
        const bool upper_only = upper && std::string_view(upper) == "1";
        const bool detail = boundaries && std::string_view(boundaries) == "1";
        // The service profiler consumes the per-quantum clock. Never silently
        // disable an incompatible diagnostic or report fabricated engine time.
        const auto* legacy = upper_only ? std::getenv("PS5_SERVICE_PROFILE") : nullptr;
        if (upper_only && (detail || cpu::arm_native_service_timing(engine) ||
                           (legacy && std::string_view(legacy) == "1")))
            throw std::runtime_error("arm_upper_incompatible_timing");
        OuterClock outer(measure_outer, measure_outer ? OuterClock::ns(Clock::now()) : 0,
                         detail, upper_only);
#else
        constexpr bool upper_only = false;
#endif
        if (!result.in_initializer && limits.upload_slices) {
            const auto slice_cap = UploadSlices::max_timeout(live_progression);
            session.enable_upload_slices(limits.max_dispatches, std::min(limits.timeout, slice_cap),
                                         limits.preserve_join_time, live_progression);
        }
        bool stopped_at_submission = false;
        std::string capture_reason;
        Clock::duration engine_time{};
        std::optional<Clock::time_point> prior_completion;
        unsigned prior_ticks{};
        unsigned prior_fast_service_returns{};
        if (live_progression) {
            if (limits.fast_live_service_ret) session.enable_fast_service_ret();
            if (limits.profile_live_cpu && !upper_only) session.measure_engine_time(engine_time);
            // Renew only after a verified submission. Whole-launch mode must
            // already have been admitted by the owner of the startup deadline.
            const auto slice = limits.interactive_loading ? loading_slice :
                FrameCpuSlice{limits.max_dispatches, limits.timeout};
            const auto* raw = std::getenv("PS5_EXPERIMENT_ARM_CLOCKLESS");
            const std::string_view option = raw ? raw : "";
            const bool clockless = (option == "1" || (option == "all" && deadline == Clock::time_point::max())) &&
                                   cpu::arm_native_active(engine);
            session.set_frame_budget(slice.dispatches, slice.timeout, limits.extended_cpu_after_submission, clockless);
            if (limits.audio_enabled()) session.enable_headless_audio();
            session.stop_after_dcb_return = limits.stop_after_submission_return;
            const auto* requested = std::getenv("PS5_EXPERIMENT_ARM_SHARE_INPUTS");
            const bool share_inputs = requested && std::string_view(requested) == "1" &&
                limits.optimize_live_capture && limits.record_draw_inputs && cpu::arm_native_active(engine);
            session.on_dcb = [&, share_inputs](const Event& event, gpu::Word sequence) {
                // Capture, display ownership and queue reuse cannot pass the
                // preceding submission, even with disjoint guest accesses.
                cpu::finish_submission(engine);
                if (!limits.headless_audio) session.pump_audio(limits.audio_sink);
                if (limits.profile_live_cpu) {
                    engine.profile_frame(sequence);
#ifdef PS5_ARM_PROFILE_AFTER
                    if (sequence == PS5_ARM_PROFILE_AFTER && cpu::arm_native_active(engine)) {
                        __llvm_profile_reset_counters();
                        std::fprintf(stderr, "ARM_PROFILE_RESET %u\n", unsigned(sequence));
                    }
                    if (sequence == PS5_ARM_PROFILE_END && cpu::arm_native_active(engine)) {
                        const int rc = __llvm_profile_dump();
                        std::fprintf(stderr, "ARM_PROFILE_DUMP %u %d\n", unsigned(sequence), rc);
                    }
#endif
                    auto& timing = result.live_cpu_timing.emplace();
                    if (prior_completion) timing.guest_and_services_us = elapsed_microseconds(Clock::now() - *prior_completion);
                    if (!upper_only) timing.unicorn_us = elapsed_microseconds(engine_time);
                    timing.dispatches = session.ticks() - prior_ticks;
                    timing.fast_service_returns = session.fast_service_ret_count() - prior_fast_service_returns;
                }
#ifdef PS5_ARM_OUTER_CLOCK
                OuterClock::Scope submission(OuterClock::capture);
#endif
                result.exit = event.exit;
                result.return_pc.reset();
                result.caller_word.reset();
                boundary(engine, startup, result);
                capture_at_boundary(session, sequence);
                if (sequence > 1 && session.prior_suspend() == sequence - 1)
                    result.submission_suspend_after = session.prior_suspend();
                stopped_at_submission = true;
                capture_reason = result.reason;
                if (limits.record_submission_attempt && result.submission)
                    limits.record_submission_attempt(result);
                if (!result.dynamic_frame || !result.dynamic_frame->decoded ||
                    result.dynamic_frame->frame_descriptor_reason ||
                    result.dynamic_frame->first_draw_scalar_reason ||
                    result.dynamic_frame->fragment_phase_prefix_reason ||
                    !result.submission_registration)
                    return false;
                // The capture writer is gone and all admission checks above
                // still run. The consumer can now copy Result without copying
                // its texture, attachment and enriched draw bytes again.
                if (share_inputs) result.draw_inputs.freeze();
                if (limits.continue_submission(result, engine, limits.cancel) == SubmissionDisposition::stop) {
                    capture_reason = "live_submission_stopped";
                    return false;
                }
                if (limits.profile_live_cpu) {
                    prior_completion = Clock::now();
                    prior_ticks = session.ticks();
                    prior_fast_service_returns = session.fast_service_ret_count();
                    engine_time = {};
                }
                if (limits.optimize_guest_cpu && sequence == 1) {
                    cpu::enable_loop_batching(engine);
                    cpu::enable_native_instruction_guard(engine);
                }
                // The consumer has taken ownership of the accepted capture.
                // No later fault may be published with those earlier bytes.
                result.clear_submission();
                stopped_at_submission = false;
                return true;
            };
        }
        try {
            if (!result.in_initializer && (startup.init_env || startup.atexit)) {
                if (startup.init_env) session.register_init_env(startup);
                result.exit = session.run_entry(traps, startup, limits.cancel).exit;
            } else {
                result.exit = session.dispatch(traps, stop).exit;
            }
        } catch (const std::exception& error) {
            result.exit = {cpu::Reason::fault, {}, error.what()};
        }
        for (const auto& [pc, count] : session.trace_counts)
            if (count) std::fprintf(stderr, "SERVICE_COUNT %llx %llu\n",
                static_cast<unsigned long long>(pc), static_cast<unsigned long long>(count));
        // Also drain on cancellation, a guest fault or an early stop while
        // the engine, input callbacks and renderer are still alive.
        if (live_progression) engine.finish_gpu_writes();
        result.post_join = session.post_join_timing();
        if (result.post_join.joined.slices)
            result.post_join.finish(result.dispatches, session.ticks(), session.execution_slices());
        result.init_env_returned = session.init_env_returned();
        result.allocation = session.allocation();
        result.ngs2_handle = session.ngs2_handle();
        result.mastering_queried = session.mastering_queried();
        result.mastering_handle = session.mastering_handle();
        result.reverb_queried = session.reverb_queried();
        result.reverb_handle = session.reverb_handle();
        result.rack_info_returned = session.rack_info_returned();
        result.agc_initialized = session.agc_initialized();
        result.pixel_writer_rejection = session.pixel_writer_rejection();
        result.event_caller_rejection = session.event_caller_check();
        result.sampler_handoff = session.sampler_handoff_checks();
        result.post_sampler_copy = session.post_sampler_copy_checks();
        result.uc_copy_contract = session.uc_copy_contract();
        result.restore_checks = session.restore_checks();
        result.video_buffers_registered = session.video_buffers_registered();
        result.uds_registered = session.uds_registered();
        result.save_data_initialized = session.save_data_initialized();
        result.common_initialized = session.common_initialized();
        result.save_dialog_initialized = session.save_dialog_initialized();
        result.save_dialog_loaded = session.save_dialog_loaded();
        result.play_events = session.play_events();
        result.thread_status = session.thread_status();
        result.voice_playing = session.voice_playing();
        result.voice_returns = session.voice_returns();
        result.voice_controls = session.voice_controls();
        result.submixer_handle = session.submixer_handle();
        result.submixer_queried = session.submixer_queried();
        result.sampler_handle = session.sampler_handle();
        result.sampler_queried = session.sampler_queried();
        result.ngs2_loaded = session.ngs2_loaded();
        result.ngs2_queried = session.ngs2_queried();
        result.pad_info_returned = session.pad_info_returned();
        result.copied = session.copied();
        result.pad_initialized = session.pad_initialized();
        result.initial_user = session.initial_user();
        result.pad_handle = session.pad_handle();
        result.user_service_priority = session.user_service_priority();
        result.video_out_handle = session.video_out_handle();
        result.game_intent_returned = session.game_intent_returned();
        result.main_entered = session.main_entered();
        result.main_services = session.main_returns();
        result.submissions_returned = session.submissions_returned();
        result.frame_budget_renewals = session.submission_budget_renewals();
        result.continuing_save_mount_result = session.continuing_save_mount_result();
        result.frame_counter_delta = session.frame_counter_delta();
        result.gpu_backend_us = session.gpu_backend_us();
        result.continued_libc_calls = session.continued_libc_calls();
        result.verified_releases = session.verified_releases();
        result.continued_shader_calls = session.continued_shader_calls();
        result.continued_platform_calls = session.continued_platform_calls();
        result.headless_audio_calls = session.headless_audio_returns();
        result.pad_feedback_calls = session.pad_feedback_returns();
        result.created_pixel_shaders = session.created_pixel_shaders();
        result.continued_texture_calls = session.continued_texture_calls();
        result.continued_texture_rows = session.continued_texture_rows();
        result.decoded_streams = session.completed_decodes();
        result.joined_workers = session.completed_joins();
        result.continued_texture_uploads = session.continued_texture_uploads();
        result.extra_fills = session.extra_fills();
        result.dt_init_entered = session.dt_init_entered();
        result.dt_init_returned = session.dt_init_returned();
        result.constructors_returned = session.constructors_returned();
        result.constructor_services = session.service_returns();
        result.atexit_returns = session.atexit_returns();
        result.callbacks_returned = session.callbacks_returned();
        result.dispatches += session.ticks();
        result.execution_slices = session.execution_slices();
        result.executed = engine.began_execution();
        if (result.executed) result.stage = result.in_initializer ? "initializer" : "execution";
        if (result.dt_init_entered && !result.dt_init_returned) result.stage = "dt_init";
        if (session.on_dcb) {
            result.return_pc.reset();
            result.caller_word.reset();
            result.target.clear();
            result.slot.reset();
            result.target_identity.reset();
        }
        if (result.exit.reason == cpu::Reason::service ||
            (session.on_dcb && result.exit.trap_pc && startup.targets.contains(result.exit.trap_pc))) {
            result.return_pc.reset();
            result.caller_word.reset();
            boundary(engine, startup, result);
            if (session.on_dcb && !stopped_at_submission) terminal_service_checkpoint(engine, startup, result);
        }
        if (result.exit.reason != cpu::Reason::service) result.reason = result.exit.detail;
        if (result.main_entered) result.stage = "main";

        if (!session.on_dcb) capture_at_boundary(session, 1);
        else if (stopped_at_submission && result.exit.reason == cpu::Reason::service) {
            result.stage = "graphics_metadata";
            result.reason = capture_reason;
        }
    };
    result.stage = "ready";
    auto interrupted = [&] {
        if (limits.cancel.stop_requested()) result.reason = "cancelled";
        else if (deadline != Clock::time_point::max() && Clock::now() >= deadline)
            result.reason = handoff && !result.in_initializer ? "startup_deadline" : "deadline";
        else if (result.dispatches >= limits.max_dispatches) result.reason = "dispatch_limit";
        else return false;
        result.exit.reason = cpu::Reason::cancelled;
        result.exit.detail = result.reason;
        return true;
    };
    const auto& entry = startup.entry;
    const auto main_module = result.module;
    // Fresh registers for each call. Only memory, including the TLS block,
    // survives a constructor's successful return.
    for (auto [address, owner] : startup.constructors) {
        result.in_initializer = true;
        if (interrupted()) return {};
        result.module = owner;
        const auto ret = std::bit_cast<std::array<uint8_t, 8>>(startup.landing);
        if (engine.memory().write(entry.rsp - 8, ret) != cpu::CopyResult::ok)
            throw std::runtime_error("startup_write_denied");
        dispatch(cpu::create_constructor(engine, {address, entry.rsp - 8, entry.fs}), startup.landing);
        if (result.exit.reason != cpu::Reason::stopped) return {};
        const auto& regs = result.exit.state;
        if (regs.rip != startup.landing || regs.rsp != entry.rsp || regs.fs != entry.fs)
            throw std::runtime_error("invalid_initializer_return");
    }
    if (interrupted()) return {};
    result.module = main_module;
    result.in_initializer = false;
    auto thread = engine.create(entry);
    if (handoff) return thread;
    dispatch(thread, 0);
    return {};
}

void attempt(Result& result, const loader::Reader& read, const loader::LinkOptions& options,
             Limits limits, Clock::time_point deadline) {
    auto interrupted = [&] {
        if (limits.cancel.stop_requested()) result.reason = "cancelled";
        else if (Clock::now() >= deadline) result.reason = "deadline";
        else return false;
        return true;
    };
    if (interrupted()) return;
    // Snapshot each module once. Map exactly the bytes used for planning,
    // even if the reader changes or a path reappears in the dependency graph.
    GeneratedImages files;
    auto plan = loader::plan_typed(result.module, [&](std::string_view name)
                                  -> std::optional<std::vector<uint8_t>> {
        if (interrupted()) return std::nullopt;
        if (auto it = files.find(name); it != files.end()) return it->second;
        auto file = read(name);
        if (file) files.emplace(name, *file);
        return file;
    }, options);
    if (interrupted()) return;
    if (auto blockers = startup_blockers(plan); !blockers.empty()) {
        result.reason = blockers.front();
        return;
    }
    auto engine = cpu::unicorn();
    result.stage = "mapping";
    auto startup = prepare_generated(*engine, plan, files, std::array{result.module});
    if (!interrupted()) run_prepared(*engine, startup, result, limits, deadline);
}
}

void Result::snapshot_attempt(cpu::GuestMemory& memory, gpu::Origin origin, gpu::Address pc,
                              gpu::Word sequence, const SubmissionRanges& ranges) {
    clear_submission();
    submission = snapshot_submission(memory, origin, pc, sequence, ranges);
}

void run_prepared(cpu::Engine& engine, const PreparedStartup& startup, Result& result,
                  Limits limits, Clock::time_point deadline) {
    // A previous submission must never qualify a new caller or supply its diagnostics.
    result.return_pc.reset();
    result.caller_word.reset();
    result.service_checkpoint.reset();
    result.clear_submission();
    result.pixel_writer_rejection = nullptr;
    result.event_caller_rejection = nullptr;
    result.sampler_handoff.reset();
    result.post_sampler_copy.reset();
    result.uc_copy_contract = nullptr;
    result.restore_checks = {};
    result.post_join = {};
    launch(engine, startup, result, limits, deadline, false);
}

unsigned start_generated(cpu::Engine& engine, const GeneratedImages& files,
                         std::span<const std::string> argv, Clock::time_point deadline) {
    if (argv.empty()) throw std::runtime_error("missing_argv");
    auto plan = loader::plan(argv.front(), [&](std::string_view name)
                             -> std::optional<std::vector<uint8_t>> {
        if (auto it = files.find(name); it != files.end()) return it->second;
        return std::nullopt;
    });
    auto startup = prepare_generated(engine, plan, files, argv);
    Result result;
    if (auto id = launch(engine, startup, result, {.max_dispatches = 1024}, deadline, true))
        return *id;
    throw std::runtime_error(result.in_initializer ? "initializer_failed:" + result.reason
                                                  : result.reason);
}

Result run_generated(std::string entry, const loader::Reader& read,
                     const loader::LinkOptions& options, Limits limits) {
    using namespace std::chrono;
    auto start = Clock::now();
    Result result;
    result.module = std::move(entry);
    try {
        auto timeout = std::clamp(limits.timeout, milliseconds::zero(), milliseconds(5000));
        attempt(result, read, options, limits, start + timeout);
    } catch (const std::exception& error) {
        result.reason = error.what();
    }
    result.elapsed_us = duration_cast<microseconds>(Clock::now() - start).count();
    return result;
}
}
