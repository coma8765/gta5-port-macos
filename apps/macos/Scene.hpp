#pragma once
#include "macos/guest_keyboard.hpp"
#include "observed_batch.hpp"

#include <memory>

namespace ps5::macos {
struct SceneState {
    int x{160}, y{90};
    bool action{};
    // Event time in uptime microseconds, zero for an unchanged Pad record.
    uint64_t input_us{};
};

// Generated Pad exercise only. All instance methods run on the main thread.
// The rendering worker receives a value snapshot, never the keyboard.
class Scene {
    struct Impl;
    std::unique_ptr<Impl> impl_;

public:
    using EventClock = uint64_t (*)();
    explicit Scene(std::shared_ptr<GuestKeyboard>, EventClock = nullptr);
    explicit Scene(services::Pad::Source);
    ~Scene();
    SceneState step(uint64_t timestamp_us);
    void resetInput();
    static gpu::SubmissionCapture capture(SceneState);
    static std::unique_ptr<ObservedBatch> batch(SceneState);
};
}
