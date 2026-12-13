#include "runtime/session.hpp"
#include "runtime/graphics.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace ps5::runtime {
void Session::start_capture(gpu::Word queue_id) {
    if (!queue_id) throw std::invalid_argument("invalid_queue_id");
    if (recording) throw std::logic_error("capture_already_started");
    if (elapsed) throw std::logic_error("capture_started_late");
    // Allocate before dispatch so recording cannot fail after presentation.
    gpu::Capture capture{queue_id, {}};
    capture.draws.reserve(gpu::max_capture_draws);
    recording = std::move(capture);
}

const gpu::Capture& Session::capture() const {
    if (!recording) throw std::logic_error("capture_not_started");
    return *recording;
}

int Session::dispatch_draw(Trap submit_site, Trap flip_site, const Submit& submit,
                           const Flip& flip, const PresentFrame& present) {
    if (runnable.size() != 1) throw std::logic_error("draw_requires_one_thread");
    auto service = [&](Trap site) {
        auto event = dispatch(std::array{site});
        if (event.exit.reason != cpu::Reason::service)
            throw std::runtime_error("draw_service: " + event.exit.detail);
        return event;
    };

    auto request = service(submit_site);
    // After consuming submit, a rejected call must never resume at the next
    // instruction. Keep the original callback status or decoding exception.
    struct CancelOnFailure {
        cpu::Engine& engine;
        bool succeeded = false;
        ~CancelOnFailure() { if (!succeeded) engine.cancel(); }
    } guard{engine};
    latest_submission.reset();
    if (submission_count == UINT32_MAX || (recording && recording->draws.size() >= gpu::max_capture_draws))
        throw gpu::Error{"capture_limit", 0};
    const auto& args = request.exit.state;
    auto& memory = engine.memory();
    gpu::CapturedDraw draw{};
    draw.submit_pc = request.exit.trap_pc;
    draw.commands_address = args.rdi;
    draw.shader_address = args.rax;
    draw.texture_address = args.r11;
    constexpr size_t stage_bytes = 3 * sizeof(gpu::Word);
    if (args.rax > UINT64_MAX - stage_bytes)
        throw gpu::Error{"shader_range", 0, args.rax, sizeof(draw.shader)};
    const SubmissionRanges ranges{recording ? recording->queue_id : 1,
        {args.rdi, sizeof(draw.commands)}, {args.rax + stage_bytes, stage_bytes},
        {args.rax, stage_bytes}, {{args.r11, sizeof(draw.texture)}}};
    gpu::SubmissionCapture local;
    try {
        local = snapshot_submission(memory, gpu::Origin::generated, draw.submit_pc,
                                    ++submission_count, ranges);
    } catch (gpu::Error& error) {
        // The generated ABI's only external resource is texture slot zero.
        if (std::string_view(error.reason) == "resource_range") {
            error.reason = "texture_range";
            error.offset = 4;
        }
        throw;
    }
    const auto& snapshot = recording ? latest_submission.emplace(std::move(local)) : local;
    const auto& frame = gpu::submit_snapshot(draw_queue, snapshot);
    if (recording) {
        std::ranges::copy(snapshot.commands.words, draw.commands.begin());
        std::ranges::copy(snapshot.fragment.words, draw.shader.begin());
        std::ranges::copy(snapshot.vertex.words, draw.shader.begin() + 3);
        std::ranges::copy(snapshot.resources.front().bytes, draw.texture.begin());
    }
    const auto fence = frame.draw.fence;
    draw.texture_version = frame.texture_version;
    draw.sync[0] = {gpu::SyncKind::submit, fence};
    if (int rc = submit(frame.draw, frame.shaders)) return rc;
    draw_queue.complete(fence);
    draw.sync[1] = {gpu::SyncKind::complete, fence};
    engine.set_r11(request.thread, fence);
    last_state.r11 = fence;
    auto display = service(flip_site);
    if (display.thread != request.thread || display.exit.state.rdi != fence)
        throw gpu::Error{"flip_fence_mismatch", frame.draw.fence_offset + 1};
    draw.flip_pc = display.exit.trap_pc;
    if (int rc = flip(fence)) return rc;
    draw_queue.flip(fence);
    draw.sync[2] = {gpu::SyncKind::flip, fence};
    if (present) {
        if (int rc = present(fence)) return rc;
        draw_queue.presented(fence);
        draw.sync[3] = {gpu::SyncKind::presented, fence};
    } else {
        draw_queue.discard(fence);
        draw.sync[3] = {gpu::SyncKind::discard, fence};
    }
    if (recording) recording->draws.push_back(draw);
    guard.succeeded = true;
    return 0;
}
}
