#include "macos/pacing.hpp"
#include <stdexcept>
using namespace ps5::macos;

static void check(bool pass, const char *why) {
    if (!pass) throw std::runtime_error(why);
}
int main() {
    check(fit(1920, 1080, 1, 32, 32) == Viewport{420, 0, 1080, 1080}, "fullscreen stretches square");
    check(fit(800, 800, 2, 1920, 1080) == Viewport{0, 175, 800, 450}, "letterbox");
    check(fit(101, 100, 2, 32, 32) == Viewport{0.5, 0, 100, 100}, "backing scale alignment");
    check(fit(0, 100, 2, 32, 32) == Viewport{}, "collapsed");

    // Simulate AppKit minimizing the view with no display-link ticks for
    // five seconds. The last pre-hide drawable is delivered after restore.
    Cadence visibility;
    visibility.record({{}, 1.00, nullptr});
    visibility.record({{}, 1.02, nullptr});
    visibility.visibility(false, 1.05);
    visibility.visibility(true, 6.05);
    visibility.record({{}, 1.04, nullptr});
    visibility.record({{}, 6.06, nullptr});
    check(visibility.stats().intervals == 1, "delayed receipt included minimized time");
    visibility.visibility(true, 6.07);
    visibility.record({{}, 6.08, nullptr});
    auto restored = visibility.stats();
    check(restored.presented == 5 && restored.intervals == 2 && std::abs(restored.fps - 50) < 1e-8,
          "restored cadence or totals");
    visibility.visibility(false, 6.09);
    visibility.record({{}, 6.10, nullptr});
    visibility.record({{}, 6.12, nullptr});
    visibility.record({{}, 0, "drawable_dropped"});
    visibility.visibility(true, 10.0);
    visibility.record({{}, 10.02, nullptr});
    restored = visibility.stats();
    check(restored.presented == 8 && restored.dropped == 1 && restored.intervals == 2,
          "occluded receipts changed cadence or lost totals");

    Cadence cadence;
    check(cadence.stats().fps == 0, "invented interval");
    double now = 1;
    cadence.record({{}, now, nullptr});
    cadence.record({{}, 0, "drawable_dropped"});
    cadence.record({{}, 0, "drawable_unavailable"});
    cadence.record({{}, 0, "presentation_command"});
    for (unsigned i = 0; i < 20; ++i) {
        now += (i < 18 ? 0.01 : 0.02);
        cadence.record({{}, now, nullptr});
    }
    auto stats = cadence.stats();
    check(stats.presented == 21 && stats.dropped == 2 && stats.errors == 1, "receipt counts");
    check(stats.intervals == 20 && std::abs(stats.fps - 20 / 0.22) < 1e-8, "measured cadence");
    check(std::abs(stats.median_ms - 10) < 1e-8 && std::abs(stats.p95_ms - 20) < 1e-8, "percentiles");
    cadence.interrupt(99);
    cadence.record({{}, 100, nullptr});
    check(cadence.stats().intervals == 20, "included pause");
    for (unsigned i = 1; i <= 125; ++i) cadence.record({{}, 100 + i * 0.025, nullptr});
    stats = cadence.stats();
    check(stats.intervals == 120 && std::abs(stats.fps - 40) < 1e-8, "rolling window");
}
