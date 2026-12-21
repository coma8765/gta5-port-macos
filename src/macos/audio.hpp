#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>

namespace ps5::macos {
// One producer (session worker), one consumer (output callback). A new session
// owns a fresh queue. Decoding a resource does not itself request playback.
class PcmQueue {
public:
    static constexpr unsigned rate = 48000;
    static constexpr size_t capacity = 4096; // stereo frames

    // Interleaved signed PCM from decode_vorbis or a future mixer. Returns
    // accepted frames. Retain the suffix for retry. Unsupported input returns
    // zero without consuming any data. No borrowed storage escapes this call.
    size_t submit(std::span<const int16_t> pcm, unsigned channels, unsigned sample_rate) noexcept;

    // Always fills the supplied stereo buffer. No allocation, locks or waits.
    void render(std::span<int16_t> stereo) noexcept;
    void pause(bool paused) noexcept { paused_.store(paused); }
    uint64_t consumed_frames() const noexcept { return read_.load(std::memory_order_acquire); }
    uint64_t underrun_frames() const noexcept { return missing_.load(std::memory_order_relaxed); }

private:
    static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
    static_assert((capacity & (capacity - 1)) == 0);
    std::array<int16_t, capacity * 2> samples_{};
    std::atomic<uint64_t> written_{}, read_{}, missing_{};
    std::atomic<bool> paused_{};
};

// Optional Core Audio adapter. Prefill before start. Construct and destroy on
// the control thread outside the render callback, joining the producer before
// destruction. Device setup and teardown may block. Pause preserves queued PCM.
class AudioOutput {
public:
    AudioOutput();
    ~AudioOutput();
    void start();
    size_t submit(std::span<const int16_t> pcm, unsigned channels, unsigned rate) noexcept {
        return queue_.submit(pcm, channels, rate);
    }
    void pause(bool paused) noexcept { queue_.pause(paused); }
    uint64_t consumed_frames() const noexcept { return queue_.consumed_frames(); }
    uint64_t underrun_frames() const noexcept { return queue_.underrun_frames(); }

private:
    struct Device;
    PcmQueue queue_;
    std::unique_ptr<Device> device_;
};
}
