#pragma once
#include "macos/pad_channel.hpp"
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// Mirror keyboard directions on the left stick, as in scripted gameplay.
inline services::Pad::Input window_pad_input(uint32_t buttons) {
    services::Pad::Input input{.buttons = buttons};
    switch (buttons & 0xa0) {
        case 0x80: input.left_x = 0; break;
        case 0x20: input.left_x = 255; break;
        case 0xa0: input.buttons &= ~0xa0u; break;
    }
    switch (buttons & 0x50) {
        case 0x10: input.left_y = 0; break;
        case 0x40: input.left_y = 255; break;
        case 0x50: input.buttons &= ~0x50u; break;
    }
    return input;
}

// Packed Metal buffer shared with the validated guest writeback. The
// presenter must retain the lease until its own command buffer completes.
struct DisplayFrame {
    std::shared_ptr<const void> buffer;
    size_t offset{};
    uint32_t width{}, height{};
};
struct Window {
    std::shared_ptr<macos::PadChannel> pad = std::make_shared<macos::PadChannel>();
    services::Pad::Source pad_source() const { return macos::pad_source(pad); }
    // The window thread owns both held keys and the channel writer.
    // Drop all input from the loading period before creating a new reader.
    std::function<bool()> reset_pad;
    services::Pad::Source resume_pad_source() const {
        if (!pad || !reset_pad || !reset_pad())
            throw std::runtime_error("window_pad_reset_failed");
        return pad_source();
    }
    enum class Audio { muted, buffering, playing, unavailable };
    std::atomic<Audio> audio{Audio::muted};
    std::atomic<bool> closed{};
    std::atomic<uint64_t> shown{};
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
    virtual void present(DisplayFrame, uint32_t sequence, uint64_t guest_us, uint64_t gpu_us,
                         std::optional<uint64_t> runtime_us = std::nullopt) = 0;
    virtual ~Window() = default;
};
int run_window(std::function<int(Window&)> launch);
}
