#pragma once

#include <string_view>

namespace ps5::runtime::live_profile {
enum class StepControl { invalid, advance, cross, stop, right, jump_right, left, hold_cross, wiggle };

inline StepControl step_action(std::string_view action) {
    if (action == "advance") return StepControl::advance;
    if (action == "cross") return StepControl::cross;
    if (action == "wiggle") return StepControl::wiggle;
    if (action == "left") return StepControl::left;
    if (action == "hold-cross") return StepControl::hold_cross;
    if (action == "right") return StepControl::right;
    if (action == "jump-right") return StepControl::jump_right;
    if (action == "stop") return StepControl::stop;
    return StepControl::invalid;
}

inline StepControl step_control(std::string_view text, std::string_view receipt) {
    const auto newline = text.find('\n');
    if (newline == text.npos || newline + 1 >= text.size() || !text.ends_with('\n') || receipt.empty() ||
        text.substr(newline + 1, text.size() - newline - 2) != receipt) return StepControl::invalid;
    return step_action(text.substr(0, newline));
}

struct PadHold {
    StepControl action{};
    unsigned remaining{};
    bool active() const { return remaining != 0; }
    void start(StepControl command) { action = command; remaining = 24; }
    bool left() const {
        return action == StepControl::left ||
               (action == StepControl::wiggle && ((24 - remaining) / 4) % 2 == 0);
    }
    bool retire() { return active() && --remaining == 0; }
};

enum class CrossPulse { idle, press, release };
inline CrossPulse next_cross_sample(CrossPulse& state) {
    const auto sample = state;
    state = state == CrossPulse::press ? CrossPulse::release : CrossPulse::idle;
    return sample;
}
}
