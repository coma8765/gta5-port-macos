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
    unsigned count{1}, start_tick{};

    void released(unsigned uploads, unsigned elapsed, std::stop_token cancel,
                  unsigned& max_ticks, Clock::time_point& deadline, Clock::time_point now = Clock::now()) {
        if (!dispatches || dispatches > 65536 || timeout <= std::chrono::milliseconds::zero() ||
            timeout > std::chrono::seconds(5) || count >= cap || uploads != count ||
            elapsed <= start_tick || elapsed > max_ticks || elapsed > count * dispatches ||
            cancel.stop_requested() || now >= deadline) return;
        ++count;
        start_tick = elapsed;
        max_ticks = elapsed + dispatches;
        deadline = now + timeout;
    }
};
}
