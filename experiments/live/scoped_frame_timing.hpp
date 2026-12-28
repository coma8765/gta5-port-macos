#pragma once
#include <chrono>
#include <cstdint>

namespace ps5::runtime::live_profile {
// Owned by the session thread. Count wall time outside graphics services,
// including guest scheduling and service waits. Engine time is nested in it.
class ScopedFrameTiming {
    using Clock = std::chrono::steady_clock;
    Clock::time_point resumed;
    Clock::duration elapsed{}, previous_engine{};
public:
    struct Sample { uint64_t guest_us, runtime_us; };
    Clock::duration engine{};
    explicit ScopedFrameTiming(Clock::time_point start = Clock::now()) : resumed(start) {}

    void pause(Clock::time_point now) { elapsed += now - resumed; }
    void resume(Clock::time_point now) { resumed = now; }

    // A flip occurs inside a graphics service. Multiple submissions can
    // precede one flip, so consume accumulated intervals only at the flip.
    Sample flip(Clock::duration cumulative_engine) {
        const auto guest = cumulative_engine - previous_engine;
        previous_engine = cumulative_engine;
        const auto runtime = elapsed - guest;
        elapsed = {};
        auto us = [](Clock::duration d) -> uint64_t {
            return d > Clock::duration::zero() ?
                std::chrono::duration_cast<std::chrono::microseconds>(d).count() : 0;
        };
        return {us(guest), us(runtime)};
    }

    struct Graphics {
        ScopedFrameTiming* timing;
        explicit Graphics(ScopedFrameTiming* t) : timing(t) {
            if (timing) timing->pause(Clock::now());
        }
        ~Graphics() { if (timing) timing->resume(Clock::now()); }
    };
};
}
