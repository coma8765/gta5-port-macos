#pragma once

#ifndef PS5_ARM_CAPTURE_REFRESH
#define PS5_CAPTURE_STORAGE(expression) expression
#else
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <string_view>

namespace ps5::cpu {

// Per paused submission. Time only outermost operations on this host thread.
// Request sizes include retries and refused reads, not unique memory traffic.
template<class Clock>
class CaptureRefreshProbe {
    static inline thread_local CaptureRefreshProbe* current{};
    CaptureRefreshProbe* const previous{current};
    bool active{}, busy{};

    static uint64_t elapsed(typename Clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    }
public:
    enum PhaseId { geometry, first, descriptors, backings, draws };
    enum Operation { read, visibility, ownership, storage };
    struct Cost { uint64_t calls{}, ns{}; };
    Cost costs[4]{};
    uint64_t requested{}, scope_ns{};
    unsigned mask{};
    const bool timed;
    const bool enabled;

    explicit CaptureRefreshProbe(const char* mode)
        : timed(mode && std::string_view(mode) == "1"),
          enabled(timed || (mode && std::string_view(mode) == "counts")) {
        current = enabled ? this : nullptr;
    }
    CaptureRefreshProbe(const CaptureRefreshProbe&) = delete;
    ~CaptureRefreshProbe() { current = previous; }

    struct Phase {
        CaptureRefreshProbe* probe{current};
        typename Clock::time_point start{};
        explicit Phase(PhaseId id) {
            if (!probe) return;
            if (probe->active) { probe = nullptr; return; }
            probe->active = true;
            probe->mask |= 1U << id;
            if (probe->timed) start = Clock::now();
        }
        Phase(const Phase&) = delete;
        Phase& operator=(const Phase&) = delete;
        ~Phase() {
            if (!probe) return;
            if (probe->timed) probe->scope_ns += elapsed(start);
            probe->active = false;
        }
    };

    struct Leaf {
        CaptureRefreshProbe* probe{current};
        Operation op;
        typename Clock::time_point start{};
        explicit Leaf(Operation what, uint64_t bytes = 0) : op(what) {
            if (!probe || !probe->active || probe->busy) { probe = nullptr; return; }
            probe->busy = true;
            ++probe->costs[op].calls;
            if (op == read) probe->requested += bytes;
            if (probe->timed) start = Clock::now();
        }
        Leaf(const Leaf&) = delete;
        Leaf& operator=(const Leaf&) = delete;
        ~Leaf() {
            if (!probe) return;
            if (probe->timed) probe->costs[op].ns += elapsed(start);
            probe->busy = false;
        }
    };

    static auto allocate(auto action) {
        Leaf timer(storage);
        return action();
    }

    void report(unsigned frame) const {
        if (!enabled) return;
        std::fprintf(stderr,
            "ARM_CAPTURE_REFRESH frame=%u timed=%u mask=%u scope_ns=%" PRIu64
            " reads=%" PRIu64 " requested=%" PRIu64 " read_ns=%" PRIu64
            " visibility=%" PRIu64 " visibility_ns=%" PRIu64
            " ownership=%" PRIu64 " ownership_ns=%" PRIu64
            " storage=%" PRIu64 " storage_ns=%" PRIu64 "\n",
            frame, unsigned(timed), mask, scope_ns, costs[read].calls, requested, costs[read].ns,
            costs[visibility].calls, costs[visibility].ns, costs[ownership].calls, costs[ownership].ns,
            costs[storage].calls, costs[storage].ns);
    }
};
using CaptureRefresh = CaptureRefreshProbe<std::chrono::steady_clock>;

}
#define PS5_CAPTURE_STORAGE(expression) ::ps5::cpu::CaptureRefresh::allocate([&] { return expression; })
#endif
