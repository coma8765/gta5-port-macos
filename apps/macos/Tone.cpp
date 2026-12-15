#include "Tone.hpp"

#include <cmath>
#include <numbers>

namespace ps5::macos::tone_detail {
dispatch_queue_t control() {
    static auto queue = dispatch_queue_create("ps5.generated.audio", DISPATCH_QUEUE_SERIAL);
    return queue;
}

namespace {
// A quiet 40 ms pulse with smooth attack and release. Leave room for two
// complete pulses if a concurrent callback reports silence during submission.
constexpr size_t frames = PcmQueue::rate / 25;
static_assert(2 * frames <= PcmQueue::capacity);
const auto samples = [] {
    std::array<int16_t, frames> result{};
    for (size_t i = 0; i < frames; ++i) {
        const auto envelope = std::sin(std::numbers::pi * i / (frames - 1));
        const auto wave = std::sin(2 * std::numbers::pi * 660 * i / PcmQueue::rate);
        result[i] = std::lround(1400 * wave * envelope * envelope);
    }
    return result;
}();
}

std::span<const int16_t> chime() { return samples; }
}
