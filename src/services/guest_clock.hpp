#pragma once

#include <chrono>
#include <ctime>
#include <stdexcept>

namespace ps5::services {
// Serialized services and the guest scheduler share this host thread. Only
// guest time uses this projection. Host deadlines, profiling and other
// threads continue to sample their original clocks.
class GuestClock {
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    using Duration = Clock::duration;
    using System = std::chrono::system_clock;
    inline static thread_local const GuestClock* active = nullptr;
    const GuestClock* previous = active;
    const unsigned scale;
    Time anchor{};
    timespec real{}, monotonic{};

    timespec project(timespec origin) const {
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(steady_now() - anchor);
        const auto ns = elapsed.count() + origin.tv_nsec;
        origin.tv_sec += ns / 1'000'000'000;
        origin.tv_nsec = ns % 1'000'000'000;
        return origin;
    }

public:
    static constexpr unsigned max_divisor = 32;

    explicit GuestClock(unsigned divisor = 1) : scale(divisor) {
        if (!scale || scale > max_divisor) throw std::runtime_error("invalid_guest_clock_divisor");
        if (scale != 1) {
            if (::clock_gettime(CLOCK_REALTIME, &real) || ::clock_gettime(CLOCK_MONOTONIC, &monotonic))
                throw std::runtime_error("clock_unavailable");
            anchor = Clock::now();
        }
        active = scale == 1 ? nullptr : this;
    }
    GuestClock(const GuestClock&) = delete;
    GuestClock& operator=(const GuestClock&) = delete;
    ~GuestClock() { active = previous; }

    static unsigned divisor() { return active ? active->scale : 1; }
    static Time steady_at(Time host) {
        if (!active) return host;
        const auto start = active->anchor.time_since_epoch().count();
        const auto delta = __int128(host.time_since_epoch().count()) - start;
        return Time{Duration{Duration::rep(start + delta / active->scale)}};
    }
    static Time steady_now() { return steady_at(Clock::now()); }

    // Convert an absolute guest wakeup once, rounding no earlier than the
    // corresponding guest tick. Keep distant/sentinel waits representable.
    static Time host_deadline(Time guest) {
        if (!active) return guest;
        const auto start = active->anchor.time_since_epoch().count();
        const auto delta = __int128(guest.time_since_epoch().count()) - start;
        const auto result = start + delta * active->scale;
        if (result > Duration::max().count()) return Time::max();
        if (result < Duration::min().count()) return Time::min();
        return Time{Duration{Duration::rep(result)}};
    }

    static System::time_point realtime_now() {
        if (!active) return System::now();
        const auto ts = active->project(active->real);
        return System::from_time_t(ts.tv_sec) +
               std::chrono::duration_cast<System::duration>(std::chrono::nanoseconds(ts.tv_nsec));
    }
    static std::time_t seconds_now() {
        return active ? active->project(active->real).tv_sec : std::time(nullptr);
    }
    static int read(clockid_t id, timespec* output) {
        // Process and thread CPU accounting are not elapsed-time clocks.
        if (!active || (id != CLOCK_REALTIME && id != CLOCK_MONOTONIC)) return ::clock_gettime(id, output);
        *output = active->project(id == CLOCK_REALTIME ? active->real : active->monotonic);
        return 0;
    }
};
}
