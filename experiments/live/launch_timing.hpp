#pragma once

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>

namespace ps5::runtime::live_profile {

// One selected image per exec. Only the launch owner updates these milestones.
// Use Python monotonic_ns's uptime clock throughout. Darwin steady_clock
// includes sleep, so sample at the retirement callback instead of mixing epochs.
struct LaunchTiming {
    uint64_t selection{}, entry{}, preparing{}, admitted{};

    static uint64_t now() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
    static double ms(uint64_t ns) { return ns / 1e6; }

    static uint64_t take(const char* key) {
        const char* raw = std::getenv(key);
        if (!raw) return 0;
        uint64_t value{};
        const auto end = raw + std::strlen(raw);
        const auto parsed = std::from_chars(raw, end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end) value = 0;
        ::unsetenv(key);
        return value;
    }

    void begin() {
        const auto exec = take("PS5_ARM_EXEC_NS");
        if (!exec) return;
        const auto entered = now();
        selection = take("PS5_ARM_SELECTION_NS");
        if (!selection || selection > exec || exec > entered) return;
        entry = entered;
        std::fprintf(stderr, "ARM_LAUNCH {\"exec_ms\":%.6f,\"selection_to_entry_ms\":%.6f}\n",
                     ms(entry - exec), ms(entry - selection));
    }

    void prepare() {
        if (entry) preparing = now();
    }

    void accept() {
        if (!preparing) return;
        admitted = now();
        std::fprintf(stderr, "ARM_LAUNCH {\"admission_ms\":%.6f,\"entry_to_admission_ms\":%.6f,"
                     "\"selection_to_admission_ms\":%.6f}\n",
                     ms(admitted - preparing), ms(admitted - entry), ms(admitted - selection));
    }

    void flip() {
        if (!admitted) return;
        const auto retired = now();
        std::fprintf(stderr, "ARM_LAUNCH {\"admission_to_flip_ms\":%.6f,\"selection_to_first_flip_ms\":%.6f}\n",
                     ms(retired - admitted), ms(retired - selection));
        admitted = 0;
    }
};

inline LaunchTiming launch_timing;

} // namespace ps5::runtime::live_profile
