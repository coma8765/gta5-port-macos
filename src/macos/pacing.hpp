#pragma once
#include "macos/frame_queue.hpp"
#include <algorithm>
#include <numeric>
#include <string_view>

namespace ps5::macos {
struct Viewport {
    double x, y, width, height;
    bool operator==(const Viewport&) const = default;
};

// Compute letterboxing in backing pixels, then return a layer frame in
// points. Never resize the producer's texture or allocate display-sized copies.
inline Viewport fit(double width, double height, double scale, double sourceWidth, double sourceHeight) {
    if (!(width > 0 && height > 0 && scale > 0 && sourceWidth > 0 && sourceHeight > 0)) return {};
    auto w = std::floor(width * scale), h = std::floor(height * scale);
    const auto ratio = std::min(w / sourceWidth, h / sourceHeight);
    auto x = std::round(sourceWidth * ratio), y = std::round(sourceHeight * ratio);
    return {std::floor((w - x) / 2) / scale, std::floor((h - y) / 2) / scale, x / scale, y / scale};
}

struct FrameStats {
    uint64_t presented{}, dropped{}, errors{};
    size_t intervals{};
    double fps{}, median_ms{}, p95_ms{}, p99_ms{};
};

// Totals cover the whole session. Timing uses the latest 120 positive
// drawable intervals, never submission times or requested refresh rates.
class Cadence {
    FrameStats totals;
    std::array<double, 120> intervals{};
    size_t cursor{};
    double previous{}, cutoff{};
    bool visible{true};

public:
    void interrupt(double now) {
        previous = 0;
        cutoff = std::max(cutoff, now);
    }
    void visibility(bool shown, double now) {
        if (visible == shown) return;
        visible = shown;
        interrupt(now);
    }
    void record(const Receipt& receipt) {
        if (receipt.error) {
            const std::string_view reason(receipt.error);
            if (reason == "drawable_dropped" || reason == "drawable_unavailable") ++totals.dropped;
            else ++totals.errors;
            return;
        }
        ++totals.presented;
        // The host and drawable timestamps use the Core Animation clock.
        // Delayed pre-restore callbacks still count, but cannot seed timing.
        if (!visible || receipt.presented <= cutoff) return;
        if (previous && receipt.presented > previous) {
            intervals[cursor] = receipt.presented - previous;
            cursor = (cursor + 1) % intervals.size();
            if (totals.intervals < intervals.size()) ++totals.intervals;
        }
        previous = std::max(previous, receipt.presented);
    }
    FrameStats stats() const {
        auto result = totals;
        if (const auto n = totals.intervals) {
            auto samples = intervals;
            std::sort(samples.begin(), samples.begin() + n);
            result.fps = n / std::accumulate(samples.begin(), samples.begin() + n, 0.0);
            result.median_ms = 500 * (samples[(n - 1) / 2] + samples[n / 2]);
            result.p95_ms = 1000 * samples[(95 * n - 1) / 100];
            result.p99_ms = 1000 * samples[(99 * n - 1) / 100];
        }
        return result;
    }
};
}
