#pragma once
#include <chrono>
#include <stop_token>

namespace ps5::runtime {
// A fresh slice discards the unused part of the previous one. Dispatch
// counts remain cumulative across the same guest session.
struct UploadSlices {
    using Clock = std::chrono::steady_clock;
    static constexpr unsigned cap = 8;
    unsigned dispatches{};
    std::chrono::milliseconds timeout{};
    unsigned count{1}, start_tick{}, releases{}, joins{}, last_tick{};

    // An upload earns at most one renewal. Keep unused renewals for
    // later verified progress instead of burning a slice on every row set.
    void joined(unsigned workers, unsigned elapsed, std::stop_token cancel,
                unsigned& max_ticks, Clock::time_point& deadline, Clock::time_point now = Clock::now()) {
        if (!releases || workers != joins + 1 || workers > 16) return;
        progress(joins, elapsed, cancel, max_ticks, deadline, now);
    }

    void released(unsigned uploads, unsigned elapsed, std::stop_token cancel,
                  unsigned& max_ticks, Clock::time_point& deadline, Clock::time_point now = Clock::now()) {
        if (uploads != releases + 1) return;
        progress(releases, elapsed, cancel, max_ticks, deadline, now);
    }

private:
    void progress(unsigned& counter, unsigned elapsed, std::stop_token cancel,
                  unsigned& max_ticks, Clock::time_point& deadline, Clock::time_point now) {
        if (!dispatches || dispatches > 65536 || timeout <= std::chrono::milliseconds::zero() ||
            timeout > std::chrono::seconds(5) || count >= cap ||
            elapsed <= last_tick || elapsed > max_ticks || elapsed > count * dispatches ||
            cancel.stop_requested() || now >= deadline) return;
        last_tick = elapsed;
        ++counter;
        if (releases < count) return;
        if (count > 1 && 2 * (elapsed - start_tick) < dispatches && deadline - now > timeout / 2) return;
        ++count;
        start_tick = elapsed;
        max_ticks = elapsed + dispatches;
        deadline = now + timeout;
    }
};
}
