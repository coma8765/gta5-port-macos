#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>

struct DisplayFrame {
    char variant;
    unsigned fence;
    float gain;
    std::array<uint8_t, 4096> rgba;
};

using Present = std::function<int(const DisplayFrame&)>;
// Main thread only. Returns 77 if the host lacks a display or Metal device.
int with_window(const std::function<int(const Present&)>& run);

namespace presentation {
using Clock = std::chrono::steady_clock;
enum class Action { refresh, wait, credit, timeout, closed };

constexpr Action poll(Clock::time_point now, Clock::time_point deadline,
                      bool closed, bool pending, bool presented) {
    if (closed) return Action::closed;
    if (now >= deadline) return Action::timeout;
    if (pending) return Action::wait;
    return presented ? Action::credit : Action::refresh;
}
}
