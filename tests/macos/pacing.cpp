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
    cadence.interrupt();
    cadence.record({{}, 100, nullptr});
    check(cadence.stats().intervals == 20, "included pause");
    for (unsigned i = 1; i <= 125; ++i) cadence.record({{}, 100 + i * 0.025, nullptr});
    stats = cadence.stats();
    check(stats.intervals == 120 && std::abs(stats.fps - 40) < 1e-8, "rolling window");
}
