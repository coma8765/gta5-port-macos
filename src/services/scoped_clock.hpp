#pragma once
#include "services/guest_clock.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <sys/resource.h>

namespace ps5::services {
// AnyPS5 7251c7a8 libkernel/Time/Time.cpp. Return guest errno so the
// kernel and POSIX front ends can apply their own return conventions.
inline uint32_t read_scoped_clock(uint32_t id, std::array<int64_t, 2>& value,
                                  std::optional<uint64_t> process_ns = {}) {
    if (id >= 16 && id <= 19) return 5;
    if (id == 15 && process_ns) {
        value = {int64_t(*process_ns / 1000000000), int64_t(*process_ns % 1000000000)};
        return 0;
    }
    if (id == 1 || id == 2 || id == 21) {
        rusage usage{};
        if (getrusage(RUSAGE_SELF, &usage)) return 22;
        auto micros = [](timeval t) { return int64_t(t.tv_sec) * 1000000 + t.tv_usec; };
        const auto cpu = micros(usage.ru_utime) + (id == 1 ? 0 : micros(usage.ru_stime));
        value = {cpu / 1000000, cpu % 1000000 * 1000};
        return 0;
    }
    clockid_t clock;
    switch (id) {
    case 0: case 9: case 10: case 13: clock = CLOCK_REALTIME; break;
    case 4: case 5: case 7: case 8: case 11: case 12: case 20: clock = CLOCK_MONOTONIC; break;
    case 14: clock = CLOCK_THREAD_CPUTIME_ID; break;
    case 15: clock = CLOCK_PROCESS_CPUTIME_ID; break;
    default: return 22;
    }
    timespec now{};
    if (GuestClock::read(clock, &now)) return 22;
    if (id == 20) {
        // Slow clock advances once per 64 monotonic seconds. Quantize
        // the 32768 Hz tick count to the guest's microsecond resolution.
        const auto ticks = now.tv_sec % 64 * 512 + now.tv_nsec * 512 / 1000000000;
        value = {now.tv_sec / 64, ticks * 1000000 / 32768 * 1000};
    } else value = {now.tv_sec, id == 13 ? 0 : now.tv_nsec};
    return 0;
}
}
