#include "runtime/session.hpp"

#include <bit>
#include <stdexcept>
#include <utility>

namespace ps5::runtime {
namespace {
// Fixed-size synthetic ABI. Never retain guest pointers across a CPU resume.
template<class T>
T snapshot(cpu::GuestMemory& memory, uint64_t address, const char* reason, size_t offset) {
    static_assert(std::endian::native == std::endian::little);
    std::array<uint8_t, sizeof(T)> bytes{};
    if (memory.read(address, bytes) != cpu::CopyResult::ok)
        throw gpu::Error{reason, offset, address, bytes.size()};
    return std::bit_cast<T>(bytes);
}
}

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
    if (recording && recording->draws.size() >= gpu::max_capture_draws)
        throw gpu::Error{"capture_limit", 0};
    const auto& args = request.exit.state;
    auto& memory = engine.memory();
    gpu::CapturedDraw draw{};
    draw.submit_pc = request.exit.trap_pc;
    draw.commands_address = args.rdi;
    draw.shader_address = args.rax;
    draw.texture_address = args.r11;
    draw.commands = snapshot<decltype(draw.commands)>(memory, args.rdi, "command_range", 0);
    draw.shader = snapshot<decltype(draw.shader)>(memory, args.rax, "shader_range", 0);
    draw.texture = snapshot<decltype(draw.texture)>(memory, args.r11, "texture_range", 4);
    const gpu::Snapshot resources[]{{args.r11, draw.texture}};
    const auto code = std::span(draw.shader);
    const auto& frame = draw_queue.submit({draw.commands, resources}, code.last(3), code.first(3));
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
