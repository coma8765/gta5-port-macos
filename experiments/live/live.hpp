#pragma once
#include "modes.hpp"
#include "runtime/bounded.hpp"
#include <filesystem>

namespace ps5::runtime {
// The CLI qualifies the local backend before requesting execution.
struct LiveReport {
    Result result;
    std::optional<bool> unchanged;
    unsigned eager{}, relative{}, lazy{}, deferred{};
    bool verified{}, texture_source_released{};
    unsigned verified_prefixes{}, prefix_dispatches{};
};
// Advance only from a verified boundary. Preserve the last attempt on
// interruption, including all dispatches charged to preceding sessions.
inline void checkpoints(LiveReport& report, std::span<const LiveMode> stages,
                        unsigned budget, auto attempt) {
    for (auto mode : stages) {
        if (!budget) {
            report.verified = false;
            report.result.reason = "dispatch_limit";
            return;
        }
        LiveReport current;
        current.prefix_dispatches = report.prefix_dispatches + report.result.dispatches;
        current.verified_prefixes = report.verified_prefixes + report.verified;
        try {
            attempt(mode, current, budget);
        } catch (...) {
            if (current.result.executed || !report.result.executed) report = std::move(current);
            report.verified = false;
            throw;
        }
        report = std::move(current);
        if (!report.verified) return;
        if (report.result.dispatches > budget) throw std::runtime_error("dispatch_limit");
        budget -= report.result.dispatches;
    }
}
LiveReport live(const std::filesystem::path&, LiveMode, Limits);
}
