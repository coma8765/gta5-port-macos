#include "runtime/session.hpp"
#include "gpu/commands.hpp"

#include <bit>
#include <stdexcept>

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

int Session::dispatch_draw(Trap submit_site, Trap flip_site, const Submit& submit, const Flip& flip) {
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
    auto args = request.exit.state;
    auto& memory = engine.memory();
    const auto words = snapshot<std::array<gpu::Word, 18>>(memory, args.rdi, "command_range", 0);
    const auto shader = snapshot<std::array<gpu::Word, 2>>(memory, args.rax, "shader_range", 0);
    const auto texture = snapshot<std::array<uint8_t, 16>>(memory, args.r11, "texture_range", 4);
    const gpu::Snapshot resources[]{{args.r11, texture}};
    const auto triangle = gpu::decode_triangle({words, resources});
    const auto gain = gpu::fragment_gain(shader);

    if (int rc = submit(triangle, gain)) return rc;
    engine.set_r11(request.thread, triangle.fence);
    last_state.r11 = triangle.fence;
    auto display = service(flip_site);
    if (display.thread != request.thread || display.exit.state.rdi != triangle.fence)
        throw gpu::Error{"flip_fence_mismatch", 11};
    const int rc = flip(triangle.fence);
    guard.succeeded = rc == 0;
    return rc;
}
}
