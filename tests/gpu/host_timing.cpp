#include "host_timing.hpp"

#include <limits>

using ps5::gpu::HostTiming;

int main() {
    HostTiming t;
    t.valid = true;
    t.wait_begin = 100;
    t.head = {20, 130};
    t.tail = {160, 220};
    if (t.excluded_ns(50, 250) != 90) return 1; // Encode overlap and gap stay charged.
    if (t.excluded_ns(120, 190) != 40) return 2;
    if (t.excluded_ns(180, 250) != 40) return 3;
    if (t.excluded_ns(260, 250) != 0) return 4;
    t.head.end = 180;
    if (t.excluded_ns(50, 250) != 120) return 5;
    t.head.end = 240;
    if (t.excluded_ns(50, 250) != 140) return 6;
    t.head = {};
    t.uncertainty = 10;
    if (t.excluded_ns(50, 250) != 40) return 7;
    t.uncertainty = 31;
    if (t.excluded_ns(50, 250) != 0) return 8;

    // Steady clock leads uptime by 1 second at both samples.
    const HostTiming::Calibration a{2'000'000'000, 2'000'000'100, 1.0};
    HostTiming::Calibration b{2'010'000'000, 2'010'000'100, 1.01};
    t.commit_start = 2'003'000'000;
    t.wait_begin = 2'004'000'000;
    const auto measure = [&](double start, double end, bool split = false) {
        t.calibrate(a, b, split ? 2'001'000'000 : t.commit_start, 2'009'000'000,
                    split, 0, 0, start, end);
        return t.valid;
    };
    if (!measure(1.005, 1.008) || t.tail.start != 2'005'000'050 || t.uncertainty < 50 ||
        t.excluded_ns(t.wait_begin, b.before) != 3'000'000 - 2 * t.uncertainty) return 9;
    if (measure(1.005, 1.008, true) || t.excluded_ns(t.wait_begin, b.before)) return 10;
    if (measure(1.006, 1.005) || measure(1.002, 1.008) || measure(1.005, 1.010) ||
        measure(std::numeric_limits<double>::quiet_NaN(), 1.008)) return 11;
    t.calibrate(a, b, 2'001'000'000, 2'009'000'000, true, 1.002, 1.006, 1.007, 1.008);
    if (!t.valid || t.excluded_ns(t.wait_begin, b.before) != 3'000'050 - 3 * t.uncertainty) return 12;
    b.uptime += 0.001;
    if (measure(1.005, 1.008)) return 13;
}
