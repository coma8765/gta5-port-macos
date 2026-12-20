#pragma once

#include <string_view>

namespace ps5::runtime::live_profile {
enum class StepControl { invalid, advance, cross, stop };

inline StepControl step_control(std::string_view text, std::string_view receipt) {
    const auto newline = text.find('\n');
    if (newline == text.npos || newline + 1 >= text.size() || !text.ends_with('\n') || receipt.empty() ||
        text.substr(newline + 1, text.size() - newline - 2) != receipt) return StepControl::invalid;
    const auto action = text.substr(0, newline);
    if (action == "advance") return StepControl::advance;
    if (action == "cross") return StepControl::cross;
    if (action == "stop") return StepControl::stop;
    return StepControl::invalid;
}

enum class CrossPulse { idle, press, release };
inline CrossPulse next_cross_sample(CrossPulse& state) {
    const auto sample = state;
    state = state == CrossPulse::press ? CrossPulse::release : CrossPulse::idle;
    return sample;
}
}
