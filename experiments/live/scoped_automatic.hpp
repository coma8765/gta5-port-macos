#pragma once
#include "scoped_automatic_inputs.hpp"
#include "scoped_graphics.hpp"
#include "scoped_video.hpp"
#include "realtime.hpp"
#include "../gpu/scoped_indexed.hpp"
#include "gpu/completion_label.hpp"

namespace ps5::runtime::live_profile {
inline ScopedSyncResult stage_automatic_labels(const gpu::FrameCommands& frame,
        const gpu::WordBuffer& commands, auto& journal) {
    ScopedSyncResult result;
    std::optional<size_t> scratch;
    for (const auto& item : frame.events) {
        const auto* sync = std::get_if<gpu::SyncEvent>(&item);
        if (!sync) continue;
        using enum gpu::SyncOp;
        switch (sync->kind) {
        case nop: scratch = sync->offset; break;
        case release_mem: case standalone_release: ++result.releases; break;
        case wait_reg_mem: ++result.waits; break;
        case acquire_range: case acquire_global: case standalone_acquire: ++result.acquires; break;
        default: break;
        }
        const auto label = gpu::completion_label(*sync, commands);
        if (!label) continue;
        if (sync->kind == standalone_release) {
            const auto bytes = std::bit_cast<std::array<uint8_t,8>>(label->value);
            journal.stage(sync->address, std::span(bytes).first(label->bytes));
        } else {
            if (!scratch) throw gpu::Error{"missing_automatic_scratch", sync->offset};
            journal.stage_scratch(*scratch, sync->address, uint32_t(label->value));
        }
    }
    return result;
}

// Only the paused queue owner publishes resources, labels and display tickets.
inline ScopedGraphicsResult execute_scoped_automatic(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, ScopedVideo& video, gpu::SubmissionCapture& capture,
        uint64_t descriptor, auto&& owned, auto&& flip_ticks, QueueCompletion& completions,
        uint32_t suspended_serial, const SessionRender& render, bool* varied, bool skip_draw,
        std::stop_token stop) {
    if (stop.stop_requested()) throw std::runtime_error("cancelled");
    if (!skip_draw && !render) throw std::runtime_error("session_shader_library_required");
    auto inputs = capture_automatic_inputs(engine, mappings, shaders, capture, owned, descriptor);
    const auto& frame = inputs.frame;
    const bool resumed = frame.reset_state == gpu::no_frame_reset_packet;
    if (resumed && (capture.sequence <= 1 || suspended_serial != capture.sequence - 1))
        throw std::runtime_error("missing_automatic_suspend");
    const auto& flip = frame.flip;
    video.validate_surface(engine, mappings, flip.handle, flip.buffer);
    const auto& registration = *video.registration(flip.handle);
    const auto attachment = match_registered_attachment(frame, registration);
    auto ticket = completions.reserve(flip.buffer, frame.rendering_wait
        ? std::optional<uint32_t>{frame.rendering_wait->index} : std::nullopt);
    ScopedWriteSet journal(engine, mappings, capture, descriptor);
    for (const auto& backing : inputs.sampled)
        journal.protect_image(backing.resource.address, backing.resource.bytes.size());

    auto publish = [&](const gpu::WordBuffer& commands) {
        const auto sync = stage_automatic_labels(frame, commands, journal);
        const auto ticks = flip_ticks();
        completions.publish(ticket, [&] { journal.commit(stop); }, [&](uint32_t index) noexcept {
            video.retire_validated_flip(index, flip.argument, ticks);
        });
        return sync;
    };
    // Diagnostic only. Keep synchronization writes and flip notifications,
    // but no draw, attachment writeback, readback or host presentation.
    if (skip_draw) return {publish(capture.commands), flip.handle, flip.buffer, flip.argument};

    Result result;
    result.submission_registration = registration;
    auto& recording = result.draw_inputs.emplace();
    if (resumed) {
        result.submission_suspend_after = suspended_serial;
        struct Owner {
            cpu::Engine& engine;
            const services::ScopedMap& mappings;
            uint64_t descriptor;
            bool gpu_contains(uint64_t address, size_t bytes) const {
                exclude_agc_descriptor(descriptor, address, bytes);
                return mappings.gpu_readable(engine, address, bytes);
            }
        };
        const auto bottom = capture.commands.address;
        recording.initial_attachments = capture_tiled_attachment_loads(
            engine, Owner{engine, mappings, descriptor}, capture, frame,
            {.bottom = bottom, .top = bottom + capture.commands.words.size()*4});
    }
    recording.sampled_backings = std::move(inputs.sampled);
    recording.enriched.emplace(std::move(capture));
    const RealtimeSubmission submission{*recording.enriched, registration, frame, attachment,
                                        recording.sampled_backings, resumed, result};
    if (stop.stop_requested()) throw std::runtime_error("cancelled");
    ScopedSyncResult sync;
    const auto completed = render(submission, engine, stop, [&](const RealtimeCompletion& frame) {
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
        for (const auto& resource : frame.resources) {
            if (resource.address % 65536 == 0 && resource.bytes.size() % 65536 == 0)
                journal.stage_chain_surface(resource.address, resource.bytes);
            else journal.stage(resource.address, resource.bytes);
        }
        sync = publish(submission.capture.commands);
    });
    if (varied) *varied = gpu::indexed_rgb_varies(completed.rgba);
    return {sync, flip.handle, flip.buffer, flip.argument, completed.gpu_us};
}
}
