#pragma once

#include "macos/audio.hpp"

#include <dispatch/dispatch.h>
#include <optional>
#include <utility>

namespace ps5::macos {
namespace tone_detail {
dispatch_queue_t control();
std::span<const int16_t> chime();

// Only the control queue opens and tears down the device. The main thread
// produces PCM directly into its bounded queue, including during startup.
template<class Output>
class Session {
    struct State {
        Output output;
        std::atomic<bool> cancelled{}, failed{};

        template<class... Args>
        explicit State(Args&&... args) : output(std::forward<Args>(args)...) {}
    };

    std::unique_ptr<State> state_;
    std::optional<uint64_t> last_silence_;
    bool paused_{}, failed_{};

public:
    template<class... Args>
    explicit Session(Args&&... args) : state_(std::make_unique<State>(std::forward<Args>(args)...)) {
        dispatch_async_f(control(), state_.get(), [](void* context) {
            auto& state = *static_cast<State*>(context);
            if (state.cancelled.load()) return;
            try {
                state.output.start();
            } catch (...) {
                state.failed.store(true);
            }
        });
    }

    ~Session() { stop(); }

    bool failed() const { return state_ ? state_->failed.load() : failed_; }

    void pause(bool value) {
        if (!state_) return;
        paused_ = value;
        state_->output.pause(value);
    }

    void trigger() {
        if (!state_ || paused_ || failed()) return;
        auto& output = state_->output;
        // Ignore retriggers until the callback has rendered silence again.
        // No timers or queued actions can outlive the input session.
        if (last_silence_ == output.underrun_frames()) return;
        output.submit(chime(), 1, PcmQueue::rate);
        last_silence_ = output.underrun_frames();
    }

    void stop() {
        if (!state_) return;
        state_->cancelled.store(true);
        state_->output.pause(true);
        failed_ = failed();
        // Transfer ownership to the serial queue. Deletion runs after this
        // session's start and before the next session opens its device.
        dispatch_async_f(control(), state_.release(), [](void* context) {
            delete static_cast<State*>(context);
        });
    }
};
}

// Main thread only. For optional generated action feedback, never guest PCM.
// Pause preserves the current chime. Stop is terminal and mutes immediately.
class Tone final : public tone_detail::Session<AudioOutput> {};
}
