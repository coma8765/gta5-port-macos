#include "live.hpp"
#include "profile.hpp"
#include <iostream>

using namespace ps5::runtime;

int main() {
    using namespace live_profile;
    auto bad = adapters;
    bad[1].trap = bad[0].trap + 1;
    if (valid_registry(bad)) return 1;
    bad = adapters;
    bad[1].trap = bad[0].trap;
    if (valid_registry(bad)) return 1;
    bad = adapters;
    bad[1].module = bad[0].module;
    bad[1].nid = bad[0].nid;
    if (valid_registry(bad)) return 1;
    constexpr std::array stages{LiveMode::sampler_query, LiveMode::sampler_allocate, LiveMode::sampler_create};
    for (auto budget : {2u, 3u}) {
        LiveReport report;
        unsigned calls = 0;
        checkpoints(report, stages, budget, [&](auto mode, LiveReport& next, unsigned remaining) {
            if (remaining != budget - calls || mode != stages[calls]) throw std::logic_error("checkpoint order");
            ++calls;
            next.result.executed = next.verified = true;
            next.result.dispatches = 1;
        });
        if (calls != budget || report.verified != (budget == 3) || !report.result.executed ||
            report.prefix_dispatches + report.result.dispatches != budget ||
            (budget == 2 && report.result.reason != "dispatch_limit")) return 1;
    }
    LiveReport failed;
    checkpoints(failed, stages, 3, [](auto mode, LiveReport& next, unsigned) {
        if (mode == LiveMode::sampler_create) throw std::logic_error("continued after mismatch");
        next.result.executed = true;
        next.verified = mode == LiveMode::sampler_query;
        next.result.dispatches = 1;
    });
    if (failed.verified || failed.verified_prefixes != 1 || failed.prefix_dispatches != 1) return 1;
    LiveReport interrupted;
    try {
        checkpoints(interrupted, stages, 3, [](auto mode, LiveReport& next, unsigned) {
            if (mode != LiveMode::sampler_query) throw std::runtime_error("cancelled");
            next.result.executed = next.verified = true;
            next.result.dispatches = 1;
        });
        return 1;
    } catch (const std::runtime_error&) {
        if (interrupted.verified || !interrupted.result.executed || interrupted.result.dispatches != 1) return 1;
    }
    std::stop_source cancelled;
    cancelled.request_stop();
    for (auto mode : ps5::runtime::live_profile::ordered_modes) {
        for (bool expired : {false, true}) {
            Limits limits;
            if (expired) limits.timeout = std::chrono::milliseconds::zero();
            else limits.cancel = cancelled.get_token();
            // A limit already reached must win over even the first open.
            auto report = live("missing-source", mode, limits);
            const auto& r = report.result;
            if (r.reason != (expired ? "deadline" : "cancelled") || r.executed ||
                r.dispatches || report.verified || report.unchanged.has_value()) {
                std::cerr << r.reason << '\n';
                return 1;
            }
        }
    }
}
