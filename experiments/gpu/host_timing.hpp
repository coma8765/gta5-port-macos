#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ps5::gpu {

struct HostTiming {
    struct Span { uint64_t start{}, end{}; };
    struct Calibration { uint64_t before, after; double uptime; };

    Span head{}, tail{};
    uint64_t commit_start{}, wait_begin{}, uncertainty{};
    bool valid{};

    // Metal seconds and systemUptime share a timebase. Bracket uptime reads
    // with steady_clock on both sides of replay. Allow for floating-point
    // conversion at all three timestamps (under 2^32 seconds of uptime).
    static int64_t ticks(double seconds) {
        return seconds > 0 && seconds < 0x1p32 ? std::llround(seconds * 1e9) : 0;
    }

    void calibrate(Calibration a, Calibration b, uint64_t first_commit, uint64_t complete,
                   bool split, double head_start, double head_end, double tail_start, double tail_end) {
        valid = false;
        head = tail = {};
        uncertainty = 0;
        constexpr int64_t padding = 2048;
        const auto x = ticks(a.uptime), y = ticks(b.uptime);
        if (!x || y < x || !a.before || a.before > a.after || a.after > first_commit ||
            first_commit > commit_start || commit_start > wait_begin || wait_begin > complete ||
            complete > b.before || b.before > b.after || b.after >= (1ULL << 62)) return;
        const auto lo = std::max(int64_t(a.before) - x, int64_t(b.before) - y) - padding;
        const auto hi = std::min(int64_t(a.after) - x, int64_t(b.after) - y) + padding;
        if (lo > hi) return; // Inconsistent clocks, e.g. suspend during replay.
        const auto offset = lo + (hi - lo) / 2;
        uncertainty = hi - offset;
        const auto convert = [&](Span& span, double start, double end, uint64_t commit) {
            const auto s = ticks(start), e = ticks(end);
            if (!s || e <= s || s + offset <= 0 ||
                s + hi < int64_t(commit) || e + lo > int64_t(complete)) return false;
            span = {uint64_t(s + offset), uint64_t(e + offset)};
            return true;
        };
        valid = (!split || convert(head, head_start, head_end, first_commit)) &&
                convert(tail, tail_start, tail_end, commit_start);
    }

    // Only credit execution guaranteed to fall inside the blocked interval.
    // A late join, including a drain after completion, can leave it empty.
    uint64_t excluded_ns(uint64_t join, uint64_t complete) const {
        if (!valid || !join) return 0;
        const auto clip = [&](Span span) -> Span {
            if (span.end <= uncertainty) return {};
            const auto start = std::max({join, wait_begin, span.start + uncertainty});
            const auto end = std::min(complete, span.end - uncertainty);
            return start < end ? Span{start, end} : Span{};
        };
        const auto a = clip(head), b = clip(tail);
        const auto start = std::max(a.start, b.start), end = std::min(a.end, b.end);
        return (a.end - a.start) + (b.end - b.start) - (end > start ? end - start : 0);
    }
};

}
