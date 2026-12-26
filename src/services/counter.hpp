#pragma once

#include "services/libc_binding.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace ps5::services {
// https://github.com/DNNDHH/PS5-3.20_Libs/blob/b2a77c09cd71c01f34c790cfbe98c751a13262ad/libkernel.c#L8419-L8420
inline constexpr auto counter_frequency_nid = "BNowx2l588E";
inline constexpr auto counter_nid = "fgxnMeTNUtY";

inline bool counter_frequency_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libkernel.prx", counter_frequency_nid);
}

inline bool counter_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libkernel.prx", counter_nid);
}

// One monotonic timeline for all guest threads in a serialized session.
// The measured counter advances across sleeps. Use the measured profile's
// tick rate, independent of host CPU speed, wall clock or guest dispatches.
// https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261013-172400.log#L11737-L11750
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libkernel/Time/Time.cpp#L371-L379
class Counter {
public:
    template<class A> void checkpoint(A& ar) { ar(origin, last); }

    using Clock = std::chrono::steady_clock;
    using Time = std::chrono::time_point<Clock, std::chrono::nanoseconds>;

    explicit Counter(Time start = Clock::now()) : origin(start) {}

    static constexpr uint64_t frequency() { return 1'596'300'209; }

    // Only for intervals in which every guest thread is suspended for
    // host tooling. Advance the saved origin, retaining the monotonic floor.
    void exclude_host_pause(Time begin, Time end) {
        if (begin < origin || end <= begin) return;
        const auto ns = uint64_t(origin.time_since_epoch().count()) +
                        (uint64_t(end.time_since_epoch().count()) - begin.time_since_epoch().count());
        origin = Time(std::chrono::nanoseconds(static_cast<int64_t>(ns)));
    }

    uint64_t read(Time now = Clock::now()) {
        if (now <= origin) return last;
        // Unsigned subtraction also covers synthetic samples spanning the
        // signed clock's entire range. Scale the fraction separately so the
        // intermediate product cannot overflow even after a long session.
        const auto ns = uint64_t(now.time_since_epoch().count()) -
                        uint64_t(origin.time_since_epoch().count());
        constexpr uint64_t second = 1'000'000'000;
        const auto whole = ns / second;
        const auto fraction = (ns % second) * frequency() / second;
        if (whole > (UINT64_MAX - fraction) / frequency()) last = UINT64_MAX;
        else last = std::max(last, whole * frequency() + fraction);
        return last;
    }

private:
    Time origin;
    uint64_t last{};
};
}
