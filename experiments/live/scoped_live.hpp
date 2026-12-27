#pragma once
#include "services/pad.hpp"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <ostream>
#include <string_view>

namespace ps5::runtime::live_profile {
struct Window;
struct Checkpoints {
    const char *load{}, *save{}, *capture{}, *gpu_directory{}, *shader_store{};
    std::string_view nid;
    uint64_t calls{}, submissions{}, before_event{};
    bool initialized{}, failure{}, varied{};
    uint64_t observe{}, expected_prefix{};
    bool extended_mappings{}, pad_stdin{};
    static constexpr uint64_t max_pad_polls = 32;
    bool observe_pad{};
    uint64_t capture_after_pad_poll{};
    void report_pad_delivery(std::ostream& out, uint64_t before, const services::Pad::Delivery& delivery,
                             uint64_t indexed_flips, bool window_edge = false) const {
        if (observe_pad && before != delivery.ordinal && (delivery.ordinal <= max_pad_polls || window_edge))
            out << "pad_delivery=" << delivery.ordinal << " directions=" << delivery.directions
                << " indexed_flips=" << indexed_flips << " confirm=" << unsigned(delivery.confirm)
                << (delivery.cancel ? " cancel=1" : "") << '\n';
    }
    bool pad_capture_ready(const services::Pad::Delivery& delivery) const {
        return !capture_after_pad_poll ||
            (delivery.ordinal >= capture_after_pad_poll && !delivery.directions && !delivery.confirm && !delivery.cancel);
    }

    const char* shader_requests{};
    const char* varied_capture{};
    const char* restored_display{};
    uint64_t exports{}, shared_flips{}; // Per invocation, unlike cumulative guest submissions.
    bool shared_flip_due(uint64_t shared_indexed_flips_this_run) const {
        return shared_flips && shared_indexed_flips_this_run == shared_flips;
    }

    bool before_deadline{};
    bool deadline_due(std::chrono::steady_clock::time_point now,
                      std::chrono::steady_clock::time_point limit) const {
        return before_deadline && now < limit && limit - now <= std::chrono::seconds(30);
    }

    bool enabled() const { return load || save || observe; }
    bool parse(int argc, const char* const* argv, bool window = false) {
        for (int i = 3; i < argc; ++i) {
            std::string_view flag(argv[i]);
            if (flag == "--pad-stdin") {
                if (pad_stdin) return false;
                pad_stdin = true;
                continue;
            }
            if (flag == "--observe-pad-deliveries") {
                if (observe_pad) return false;
                observe_pad = true;
                continue;
            }
            if (flag == "--extended-mappings") {
                if (extended_mappings) return false;
                extended_mappings = true;
                continue;
            }
            if (flag == "--checkpoint-before-deadline" && !before_deadline) { before_deadline = true; continue; }
            if (flag == "--checkpoint-on-varied-flip" && !varied) { varied = true; continue; }
            if (flag == "--checkpoint-after-init" && !initialized) { initialized = true; continue; }
            if (flag == "--checkpoint-before-failure" && !failure) { failure = true; continue; }
            if (++i >= argc || !*argv[i]) return false;
            std::string_view arg(argv[i]);
            if (flag == "--shader-store" && !shader_store && arg.front() == '/') shader_store = argv[i];
            else if (flag == "--shader-requests" && !shader_requests && arg.front() == '/') shader_requests = argv[i];
            else if (flag == "--checkpoint-save" && !save) save = argv[i];
            else if (flag == "--checkpoint-load" && !load) load = argv[i];
            else if (flag == "--gpu-capture-dir" && !gpu_directory) gpu_directory = argv[i];
            else if (flag == "--capture-varied-flip" && !varied_capture) varied_capture = argv[i];
            else if (flag == "--capture-restored-display" && !restored_display) restored_display = argv[i];
            else if (flag == "--capture-submission" && !capture) capture = argv[i];
            else if (flag == "--checkpoint-before-import" && nid.empty() && arg.size() == 11) nid = arg;
            else {
                uint64_t value{};
                auto end = arg.data() + arg.size();
                auto result = std::from_chars(arg.data(), end, value);
                if (result.ec != std::errc{} || result.ptr != end || !value) return false;
                if (flag == "--capture-after-pad-poll" && !capture_after_pad_poll && value <= max_pad_polls)
                    capture_after_pad_poll = value;
                else if (flag == "--checkpoint-after-calls" && !calls) calls = value;
                else if (flag == "--checkpoint-after-submission" && !submissions) submissions = value;
                else if (flag == "--checkpoint-after-shared-flips" && !shared_flips) shared_flips = value;
                else if (flag == "--checkpoint-after-exports" && !exports) exports = value;
                else if (flag == "--checkpoint-before-event" && !before_event) before_event = value;
                else if (flag == "--checkpoint-observe-from" && !observe) observe = value;
                else return false;
            }
        }
        // External input cannot be serialized or replayed on a failure retry.
        if (pad_stdin && save) return false;
        if (window && (pad_stdin || save || restored_display)) return false;
        if (observe_pad && !pad_stdin && !window) return false;
        if (capture_after_pad_poll && !varied_capture) return false;
        if (varied_capture && (save || capture || gpu_directory)) return false;
        // A restored display is read once before scheduling any guest work.
        if (restored_display && (!load || save || capture || varied_capture || gpu_directory ||
                                 shader_requests || pad_stdin || observe)) return false;
        if (shared_flips && (!shader_store || capture)) return false;
        if (exports && !shader_requests) return false;
        if (shader_requests) {
            if (!shader_store || failure || capture) return false;
            auto directory = [](const char* name) {
                auto path = std::filesystem::path(name).lexically_normal();
                return path.has_filename() ? path : path.parent_path();
            };
            const auto requests = directory(shader_requests);
            if (requests == directory(shader_store) || (gpu_directory && requests == directory(gpu_directory)))
                return false;
        }
        return !(failure && (capture || gpu_directory)) && !(capture && gpu_directory) && int(save != nullptr) ==
            (varied || exports || before_deadline) + !!shared_flips +
            failure + initialized + !!calls + !!submissions + !!before_event + !nid.empty();
    }
};
// Host time only. Call after a committed indexed flip, never on an import,
// shader export, offscreen pass, or input poll by itself.
class ScopedFlipDeadline {
    uint64_t last_poll{};
public:
    using Time = std::chrono::steady_clock::time_point;
    static constexpr auto interval = std::chrono::minutes(6);

private:
    Time::duration credited{};
public:
    // Only finished, retired host work can return time to this interval.
    // Even a stream of export-only submissions has a finite wall limit.
    Time after_retirement(const Checkpoints& options, bool interactive, Time current,
                          Time now, Time::duration pause) {
        const bool scripted = options.pad_stdin && options.varied_capture && options.capture_after_pad_poll;
        if (options.save || !(interactive || scripted) || now >= current || pause <= Time::duration::zero())
            return current;
        const auto credit = std::min(pause,4*interval-credited);
        if (current > Time::max()-credit) return current;
        credited += credit;
        return current + credit;
    }

    Time after_flip(const Checkpoints& options, bool interactive, uint64_t poll,
                    Time current, Time now) {
        if (now >= current || options.save) return current;
        if (options.varied_capture) {
            // A bounded input capture can advance once per requested poll.
            // Repeated flips without input progress cannot keep it alive.
            if (!options.pad_stdin || !options.capture_after_pad_poll || poll <= last_poll ||
                last_poll >= options.capture_after_pad_poll) return current;
            last_poll = poll;
        } else if (!interactive) return current;
        credited = {};
        return now + interval;
    }
};
int run_scoped_live(const char*, const std::atomic_bool&, const Checkpoints&, services::Pad::Source, Window*);
}
