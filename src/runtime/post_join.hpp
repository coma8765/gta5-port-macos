#pragma once
#include <array>
#include <chrono>
#include <cstdint>

namespace ps5::runtime {
// Only explicitly tagged entries in the ordered parent launch list are milestones.
enum class StatePhase : uint8_t { first_clear, first_copy, second_copy, second_clear, none };
struct PostJoinTiming {
    using Clock = std::chrono::steady_clock;
    struct Point {
        int64_t us{};
        unsigned ticks{}, slices{};
    };
    enum class Class { join, launch, libc, platform, texture, shader };
    Point joined{}, last{}, stop{};
    std::array<Point, 4> state{};
    Class last_class{};
    unsigned last_index{};

    void begin(unsigned index, unsigned ticks, unsigned slices, Clock::time_point now = Clock::now()) {
        origin = now;
        joined = last = {0, ticks, slices};
        last_index = index;
    }
    void returned(Class kind, unsigned index, StatePhase phase, unsigned ticks, unsigned slices,
                  Clock::time_point now = Clock::now()) {
        if (!joined.slices || index <= last_index) return;
        last = point(ticks, slices, now);
        last_class = kind;
        last_index = index;
        if (kind == Class::launch && phase != StatePhase::none) state[unsigned(phase)] = last;
    }
    // Include initializer ticks so the final sample agrees with dispatch_count.
    void finish(unsigned prior, unsigned ticks, unsigned slices, Clock::time_point now = Clock::now()) {
        if (!joined.slices || stop.slices) return;
        joined.ticks += prior;
        last.ticks += prior;
        for (auto& sample : state) if (sample.slices) sample.ticks += prior;
        stop = point(prior + ticks, slices, now);
    }

private:
    Clock::time_point origin{};
    Point point(unsigned ticks, unsigned slices, Clock::time_point now) const {
        return {std::chrono::duration_cast<std::chrono::microseconds>(now - origin).count(), ticks, slices};
    }
};
}
