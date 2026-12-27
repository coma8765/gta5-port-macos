#pragma once
#include "macos/pad_channel.hpp"
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>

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

// Exactly one lease from the validated guest writeback: a packed RGBA8
// Metal buffer or a readable BGRA8Unorm texture. Hold it through completion.
struct DisplayFrame {
    std::shared_ptr<const void> buffer;
    size_t offset{};
    uint32_t width{}, height{};
    std::shared_ptr<const void> texture{};
    bool blank{};
    // A nonzero indexed flip requests a receipt for this texture.
    uint64_t poll{}, indexed_flip{};
    bool shared{};
};

// The drawable and command buffer may finish in either order. Only the
// second successful callback emits, without retaining the frame's lease.
struct WindowReceipt {
    const uint32_t sequence;
    const uint64_t poll, indexed_flip;
    const bool shared;

    WindowReceipt(const DisplayFrame& frame, uint32_t seq)
        : sequence(seq), poll(frame.poll), indexed_flip(frame.indexed_flip), shared(frame.shared) {}
    static std::shared_ptr<WindowReceipt> for_texture(const DisplayFrame& frame, uint32_t seq) {
        if (!frame.indexed_flip || !frame.texture || frame.buffer || frame.blank) return {};
        return std::make_shared<WindowReceipt>(frame,seq);
    }
    bool presented(double time) { return arrive(time > 0 ? displayed : failed); }
    bool completed(bool success) { return arrive(success ? rendered : failed); }

private:
    static constexpr unsigned displayed = 1, rendered = 2, failed = 4;
    std::atomic<unsigned> flags{};
    bool arrive(unsigned flag) {
        const auto before = flags.fetch_or(flag);
        return !(before & flag) && (before | flag) == (displayed | rendered);
    }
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
int run_window(std::function<int(Window&)> launch, bool indexed = false);
}
