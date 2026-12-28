#pragma once

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace ps5::runtime::live_profile {
// One host pass. Only the service and flip counters follow a restored guest.
// All samples are cumulative so progress never cuts a flip interval short.
class ScopedCpuTiming {
    using Clock = std::chrono::steady_clock;
    const uint64_t& services;
    const uint64_t& indexed;
    const uint64_t& chain;
    const Clock::time_point start = Clock::now();
    Clock::duration dispatch{};
    uint64_t dispatches{};

    static uint64_t ns(Clock::duration d) noexcept {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
    }
    void emit(const char* kind) const noexcept {
        const auto elapsed = ns(Clock::now() - start);
        const auto outer = ns(dispatch);
        std::fprintf(stderr, "SCOPED_CPU {\"kind\":\"%s\",\"elapsed_ns\":%" PRIu64
            ",\"dispatch_ns\":%" PRIu64 ",\"engine_ns\":%" PRIu64 ",\"residual_ns\":%" PRIu64
            ",\"dispatches\":%" PRIu64 ",\"services\":%" PRIu64
            ",\"indexed_flips\":%" PRIu64 ",\"chain_flips\":%" PRIu64 "}\n",
            kind, elapsed, outer, ns(engine), elapsed - outer, dispatches, services, indexed, chain);
    }

public:
    Clock::duration engine{};

    static bool enabled() {
        const auto* value = std::getenv("PS5_EXPERIMENT_SCOPED_CPU_TIMING");
        return value && std::string_view(value) == "1";
    }

    ScopedCpuTiming(const uint64_t& calls, const uint64_t& indexed_flips, const uint64_t& chain_flips)
        : services(calls), indexed(indexed_flips), chain(chain_flips) {}
    ScopedCpuTiming(const ScopedCpuTiming&) = delete;
    ~ScopedCpuTiming() { emit("summary"); }

    // Includes retries, scheduler sleeps and exceptional exits. Session
    // accumulates the nested time of completed engine runs independently.
    template<class Next> auto next(Next call) {
        struct Scope {
            Clock::duration& total;
            Clock::time_point before = Clock::now();
            ~Scope() { total += Clock::now() - before; }
        };
        ++dispatches;
        Scope scope{dispatch};
        return call();
    }

    void completed() const {
        if (services % 1'000'000 == 0) emit("progress");
    }
    void skipped_flip() const { emit("skipped"); }
    void indexed_flip() const { emit("indexed"); }
    void chain_flip() const { emit("chain"); }
};
}
