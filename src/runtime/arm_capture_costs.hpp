#pragma once

#include "gpu/submission_probe.hpp"
#include <chrono>
#include <cinttypes>
#include <cstdio>

namespace ps5::runtime::smem {

// Diagnostic only. Each stage is exclusive of the other stages, but includes
// any nested validation. Never add the validation subtotal to the stage times.
class CaptureCosts {
    using Clock = std::chrono::steady_clock;
    const bool enabled;
    gpu::SubmissionProbe probe;
    Clock::time_point last{};
    uint64_t reduction_checks{}, reduction_match{};
    uint64_t times[8]{};

public:
    enum Stage { provenance, reduction, registration, roots, descriptors, plan, materialize, verify };
    explicit CaptureCosts(bool on) : enabled(on), probe(on) {
        if (enabled) last = Clock::now();
    }

    void through(Stage stage) {
        if (!enabled) return;
        const auto now = Clock::now();
        times[stage] = std::chrono::duration_cast<std::chrono::nanoseconds>(now-last).count();
        last = now;
        if (stage == provenance) {
            reduction_checks = probe.validation_ns;
            reduction_match = probe.matching_ns;
        } else if (stage == reduction) {
            reduction_checks = probe.validation_ns - reduction_checks;
            reduction_match = probe.matching_ns - reduction_match;
        }
    }

    void report(unsigned sequence) {
        if (!enabled) return;
        through(verify);
        std::fprintf(stderr,
            "ARM_CAPTURE_COSTS frame=%u checks=%" PRIu64 " repeats=%" PRIu64
            " ranges=%" PRIu64 " comparisons=%" PRIu64 " generated=%" PRIu64 " overflow=%" PRIu64
            " validation_ns=%" PRIu64 " repeated_ns=%" PRIu64 " matching_ns=%" PRIu64
            " reduction_checks_ns=%" PRIu64 " reduction_match_ns=%" PRIu64
            " provenance_ns=%" PRIu64 " reduction_ns=%" PRIu64 " registration_ns=%" PRIu64
            " roots_ns=%" PRIu64 " descriptors_ns=%" PRIu64 " plan_ns=%" PRIu64
            " materialize_ns=%" PRIu64 " verify_ns=%" PRIu64 "\n",
            sequence, probe.calls, probe.repeats, probe.ranges, probe.comparisons, probe.generated, probe.overflow,
            probe.validation_ns, probe.repeated_ns, probe.matching_ns, reduction_checks, reduction_match,
            times[provenance], times[reduction], times[registration], times[roots], times[descriptors],
            times[plan], times[materialize], times[verify]);
    }
};
}
