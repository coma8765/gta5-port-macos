#pragma once
#include <chrono>
#include <optional>
#include <stop_token>

namespace ps5::runtime {
// Renewals normally discard unused time. Only a qualified parent clear
// may retain the balance of the slice active at the final worker join.
struct UploadSlices {
    using Clock = std::chrono::steady_clock;
    static constexpr unsigned cap = 8;
    static constexpr auto max_timeout(bool live_progression) {
        return std::chrono::milliseconds(live_progression ? 8000 : 5000);
    }
    unsigned dispatches{};
    std::chrono::milliseconds timeout{};
    unsigned count{1}, start_tick{}, releases{}, joins{}, last_tick{}, state_clears{};

    bool preserve_join_time{};
    bool live_progression{};
    Clock::time_point issued_deadline{};
    unsigned join_slice{};

    // An upload earns at most one renewal. Keep unused renewals for
    // later verified progress instead of burning a slice on every row set.
    void joined(unsigned workers, unsigned elapsed, std::stop_token cancel,
                unsigned& max_ticks, Clock::time_point& deadline, std::optional<Clock::time_point> now = {}) {
        if (!releases || workers != joins + 1 || workers > 16) return;
        progress(joins, elapsed, cancel, max_ticks, deadline, now);
        if (joins == 16) join_slice = count;
    }

    void released(unsigned uploads, unsigned elapsed, std::stop_token cancel,
                  unsigned& max_ticks, Clock::time_point& deadline, std::optional<Clock::time_point> now = {}) {
        if (uploads != releases + 1) return;
        progress(releases, elapsed, cancel, max_ticks, deadline, now);
    }

    // The parent finishes clearing its state after all workers return.
    // Spend at most one unused upload renewal before the next guest loop.
    void state_cleared(unsigned elapsed, std::stop_token cancel, unsigned& max_ticks,
                       Clock::time_point& deadline, std::optional<Clock::time_point> now = {}) {
        if (joins != 16 || state_clears) return;
        progress(state_clears, elapsed, cancel, max_ticks, deadline, now, true);
    }

private:
    void progress(unsigned& counter, unsigned elapsed, std::stop_token cancel,
                  unsigned& max_ticks, Clock::time_point& deadline, std::optional<Clock::time_point> now,
                  bool state_clear = false) {
        const bool clockless = deadline == Clock::time_point::max();
        if (!clockless && !now) now = Clock::now();
        if (!dispatches || dispatches > 65536 || timeout <= std::chrono::milliseconds::zero() ||
            timeout > max_timeout(live_progression) || count >= cap ||
            elapsed <= last_tick || elapsed > max_ticks || elapsed > count * dispatches ||
            cancel.stop_requested() || (!clockless && *now >= deadline)) return;
        // A shortened caller deadline is authoritative. Never carry a
        // different slice across the join or bank unused dispatches.
        const bool carry = state_clear && preserve_join_time;
        if (preserve_join_time && count > 1 && deadline != issued_deadline) return;
        if (carry && (count != join_slice || count == 1 ||
                      (!clockless && deadline > Clock::time_point::max() - timeout)))
            return;
        last_tick = elapsed;
        ++counter;
        if (releases < count) return;
        if (!state_clear && count > 1 && 2 * (elapsed - start_tick) < dispatches &&
            (clockless || deadline - *now > timeout / 2)) return;
        ++count;
        start_tick = elapsed;
        max_ticks = elapsed + dispatches;
        if (!clockless) deadline = (carry ? deadline : *now) + timeout;
        issued_deadline = deadline;
    }
};
}
