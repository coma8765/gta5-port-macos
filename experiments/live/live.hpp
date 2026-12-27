#pragma once
#include "modes.hpp"
#include "runtime/bounded.hpp"
#include "runtime/upload_slices.hpp"
#include <filesystem>
#include <iomanip>
#include <ostream>
#include <string_view>

namespace ps5::runtime {
// Only the complete, cancellable live launch may replace its own preparation
// deadline. The caller must finish preparation and check that deadline first.
inline bool clockless_live_launch(std::string_view option, LiveMode mode, const Limits& limits,
                                  bool arm_active) {
    return option == "all" && mode == LiveMode::launch && arm_active &&
           limits.timeout == UploadSlices::max_timeout(true) && limits.max_dispatches &&
           limits.dynamic_agc && limits.continue_submission && limits.upload_slices &&
           limits.preserve_join_time && limits.cancel.stop_possible() && !limits.cancel.stop_requested();
}

inline void write_event_caller_rejection(std::ostream& out, const Result& result) {
    if (result.event_caller_rejection)
        out << R"(,"event_caller_rejection":)" << std::quoted(result.event_caller_rejection);
}

inline void write_sampler_handoff(std::ostream& out, const Result& result) {
    if (!result.sampler_handoff) return;
    const auto& check = *result.sampler_handoff;
    out << R"(,"sampler_handoff":{"completion":)" << std::quoted(check.completion)
        << R"(,"key":)" << std::quoted(check.key)
        << R"(,"frame":)" << std::quoted(check.frame)
        << R"(,"owner_relation":)" << std::quoted(check.owner_relation)
        << R"(,"outer_update_link":)" << std::quoted(check.outer_update_link) << R"(,"comparisons":{)";
    const auto& field = check.fields;
    const std::pair<const char*, const char*> comparisons[]{
        {"owner_identity", field.owner_identity}, {"target_identity", field.target_identity},
        {"source_copies", field.source_copies}, {"legacy_source_identity", field.legacy_source_identity},
        {"owner_source_relation", field.owner_source_relation}, {"dcb_copy", field.dcb_copy},
        {"legacy_selector", field.legacy_selector}, {"packed_dcb_selector", field.packed_dcb_selector},
        {"selector_zero_candidate", field.selector_zero_candidate}, {"bind_frame_link", field.bind_frame_link},
        {"bind_return", field.bind_return}, {"sampler_frame_link", field.sampler_frame_link},
        {"sampler_return", field.sampler_return}, {"update_frame_link", field.update_frame_link},
        {"update_return", field.update_return}, {"enclosing_frame_link", field.enclosing_frame_link},
        {"enclosing_return", field.enclosing_return}, {"sampler_helper_candidate", field.sampler_helper_candidate},
        {"indexed_edge", field.indexed_edge}, {"indexed_selector", field.indexed_selector},
        {"indexed_source", field.indexed_source},
    };
    const char* separator = "";
    for (const auto& [name, status] : comparisons) {
        out << separator << std::quoted(name) << ':' << std::quoted(status);
        separator = ",";
    }
    out << "}}";
}

inline void write_post_sampler_copy(std::ostream& out, const Result& result) {
    if (!result.post_sampler_copy) return;
    const auto& checks = *result.post_sampler_copy;
    const std::pair<const char*, const char*> fields[]{
        {"completion", checks.completion}, {"binding", checks.binding}, {"helper", checks.helper},
        {"caller_depth", checks.caller_depth}, {"size", checks.size}, {"list_state", checks.list_state},
        {"list", checks.list}, {"destination", checks.destination}, {"source_frame", checks.source_frame},
        {"source", checks.source}, {"dcb_template", checks.dcb_template},
        {"producer_frame", checks.producer_frame}, {"producer_slot", checks.producer_slot},
        {"update_link", checks.update_link}, {"outer_edge", checks.outer_edge},
        {"caller_object", checks.caller_object}, {"member_target", checks.member_target},
        {"intermediate_call", checks.intermediate_call},
    };
    out << R"(,"post_sampler_copy":{)";
    const char* separator = "";
    for (const auto& [key, status] : fields) {
        out << separator << std::quoted(key) << ':' << std::quoted(status);
        separator = ",";
    }
    out << '}';
}

inline void write_post_join(std::ostream& out, const PostJoinTiming& timing) {
    if (!timing.stop.slices) {
        out << "null";
        return;
    }
    auto sample = [&](const PostJoinTiming::Point& p) {
        if (!p.slices) out << "null";
        else out << R"({"us":)" << p.us << R"(,"ticks":)" << p.ticks << R"(,"slices":)" << p.slices << '}';
    };
    constexpr const char* classes[]{"join", "launch", "libc", "platform", "texture", "shader"};
    out << R"({"joined":)";
    sample(timing.joined);
    constexpr const char* phases[]{"first_clear", "first_copy", "second_copy", "second_clear"};
    for (unsigned i = 0; i < timing.state.size(); ++i) {
        out << ",\"" << phases[i] << "\":";
        sample(timing.state[i]);
    }
    out << R"(,"last_class":")" << classes[unsigned(timing.last_class)]
        << R"(","last_index":)" << timing.last_index << R"(,"last":)";
    sample(timing.last);
    out << R"(,"stop":)";
    sample(timing.stop);
    out << R"(,"since_last_us":)" << timing.stop.us - timing.last.us << '}';
}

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
        // Startup upload slices and verified frame retirements each grant
        // a bounded dispatch window. A grant can precede a failed guest RET.
        if (mode == LiveMode::launch && stages.size() == 1 && report.result.executed) {
            const auto& result = report.result;
            const auto slices = result.execution_slices;
            const auto renewals = uint64_t(result.frame_budget_renewals);
            const auto returned = uint64_t(result.submissions_returned);
            const auto consumed = (uint64_t(result.dispatches) + budget - 1) / budget;
            if (!slices || slices > UploadSlices::cap || consumed > slices + renewals ||
                renewals < returned || renewals > returned + 1 ||
                (slices > 1 && (!report.texture_source_released || slices - 2 > report.result.continued_texture_uploads))) {
                report.verified = false;
                throw std::runtime_error("dispatch_limit");
            }
            return;
        }
        if (!report.verified) return;
        if (report.result.dispatches > budget) throw std::runtime_error("dispatch_limit");
        budget -= report.result.dispatches;
    }
}
bool compatibility_image(const std::filesystem::path&);
LiveReport live(const std::filesystem::path&, LiveMode, Limits);
}
