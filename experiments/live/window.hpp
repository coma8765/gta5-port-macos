#pragma once
#include "macos/pad_channel.hpp"
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>

namespace ps5::runtime::live_profile {
// Packed Metal buffer shared with the validated guest writeback. The
// presenter must retain the lease until its own command buffer completes.
struct DisplayFrame {
    std::shared_ptr<const void> buffer;
    size_t offset{};
    uint32_t width{}, height{};
};
struct Window {
    std::shared_ptr<macos::PadChannel> pad = std::make_shared<macos::PadChannel>();
    enum class Audio { muted, buffering, playing, unavailable };
    std::atomic<Audio> audio{Audio::muted};
    std::atomic<bool> closed{};
    std::atomic<uint64_t> stall_start_ns{}, stalls{}, stall_us{};
    void shader_stall(bool active) {
        const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (active) {
            ++stalls;
            stall_start_ns = now;
        } else {
            stall_us += (now - stall_start_ns.exchange(0)) / 1000;
        }
    }
    virtual void present(DisplayFrame, uint32_t sequence, uint64_t guest_us, uint64_t gpu_us) = 0;
    virtual ~Window() = default;
};
int run_window(std::function<int(Window&)> launch);
}
