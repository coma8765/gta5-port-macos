#pragma once
#include "window.hpp"
#include "macos/audio.hpp"
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// Owned by the launch worker. The device callback touches only the SPSC
// queue. Never wait for room while the guest is at a checked service call.
class WindowAudio {
    Window& window;
    macos::AudioOutput device;
    uint64_t accepted{}, dropped{}, first_signal{};
    bool started{}, confirmed{};

public:
    explicit WindowAudio(Window& ui) : window(ui) {
        device.pause(true);
        try {
            device.start();
            window.audio = Window::Audio::buffering;
            std::fputs("AUDIO core_audio=started rate=48000 channels=2\n", stderr);
        } catch (const std::runtime_error& error) {
            window.audio = Window::Audio::unavailable;
            std::fprintf(stderr, "AUDIO unavailable=%s\n", error.what());
        }
    }
    bool ready() const { return window.audio != Window::Audio::unavailable; }

    size_t room() const noexcept {
        return macos::PcmQueue::capacity - (accepted - device.consumed_frames());
    }
    void submit(std::span<const int16_t> pcm) noexcept {
        const auto copied = device.submit(pcm, 2, macos::PcmQueue::rate);
        if (!first_signal) {
            const auto written = pcm.first(copied * 2);
            const auto sample = std::find_if(written.begin(), written.end(), [](int16_t x){ return x != 0; });
            if (sample != written.end())
                first_signal = accepted + (sample - written.begin()) / 2 + 1;
        }
        accepted += copied;
        dropped += pcm.size() / 2 - copied;
        if (!started && accepted >= 1024) {
            started = true;
            device.pause(false);
        }
        if (!confirmed && first_signal && device.consumed_frames() >= first_signal) {
            confirmed = true;
            window.audio = Window::Audio::playing;
            std::fprintf(stderr, "AUDIO nonzero_pcm_consumed=1 first_frame=%llu\n", first_signal);
        }
    }

    ~WindowAudio() {
        std::fprintf(stderr, "AUDIO submitted=%llu consumed=%llu dropped=%llu underrun=%llu\n",
                     accepted, device.consumed_frames(), dropped, device.underrun_frames());
    }
};
}
