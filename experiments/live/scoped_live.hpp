#pragma once
#include "cpu_launch.hpp"
#include "realtime.hpp"
#include "services/guest_clock.hpp"
#include <atomic>
#include <charconv>
#include <cstdint>
#include <string_view>

namespace ps5::runtime::live_profile {
struct Checkpoints {
    const char *load{}, *save{}, *capture{}, *gpu_directory{};
    const char *shader_library{}, *shader_requests{}, *shader_exporter{}, *shader_store{};
    SessionRender render;
    std::string_view nid;
    uint64_t calls{}, submissions{}, before_event{};
    bool initialized{}, failure{}, varied{}, until_submission{};
    uint64_t observe{}, expected_prefix{};
    bool extended_mappings{}, validate_runtime{}, large_mappings{};
    CpuRequest request{CpuRequest::automatic};

    static constexpr uint64_t default_seconds = 360, max_seconds = 1800;
    uint64_t seconds = default_seconds;
    bool implicit_session_limit{};
    unsigned guest_clock_divisor = 1;

    bool enabled() const { return load || save || observe; }
    bool clockless_candidate(const char* runtime, const char* clockless) const {
        return implicit_session_limit && seconds == default_seconds && !enabled() && !validate_runtime &&
               runtime && std::string_view(runtime) == "1" && clockless && std::string_view(clockless) == "all";
    }
    bool parse(int argc, char** argv) {
        bool timeout_set = false, divisor_set = false;
        for (int i = 3; i < argc; ++i) {
            std::string_view flag(argv[i]);
            if (auto cpu = cpu_selector(flag)) {
                if (request != CpuRequest::automatic)
                    throw std::invalid_argument("multiple_cpu_selectors");
                request = *cpu;
                continue;
            }
            if (flag == "--stop-after-first-submission" && !until_submission) {
                until_submission = true;
                continue;
            }
            if (flag == "--validate-runtime" && !validate_runtime) { validate_runtime = true; continue; }
            if (flag == "--large-mappings") {
                if (large_mappings) return false;
                large_mappings = true;
                continue;
            }
            if (flag == "--extended-mappings") {
                if (extended_mappings) return false;
                extended_mappings = true;
                continue;
            }
            if (flag == "--checkpoint-on-varied-flip" && !varied) { varied = true; continue; }
            if (flag == "--checkpoint-after-init" && !initialized) { initialized = true; continue; }
            if (flag == "--checkpoint-before-failure" && !failure) { failure = true; continue; }
            if (++i >= argc || !*argv[i]) return false;
            std::string_view arg(argv[i]);
            if (flag == "--shader-library" && !shader_library && !arg.starts_with("--")) shader_library = argv[i];
            else if (flag == "--shader-requests" && !shader_requests && !arg.starts_with("--")) shader_requests = argv[i];
            else if (flag == "--shader-exporter" && !shader_exporter && !arg.starts_with("--")) shader_exporter = argv[i];
            else if (flag == "--shader-store" && !shader_store && !arg.starts_with("--")) shader_store = argv[i];
            else if (flag == "--checkpoint-save" && !save) save = argv[i];
            else if (flag == "--checkpoint-load" && !load) load = argv[i];
            else if (flag == "--gpu-capture-dir" && !gpu_directory) gpu_directory = argv[i];
            else if (flag == "--capture-submission" && !capture) capture = argv[i];
            else if (flag == "--checkpoint-before-import" && nid.empty() && arg.size() == 11) nid = arg;
            else {
                uint64_t value{};
                auto end = arg.data() + arg.size();
                auto result = std::from_chars(arg.data(), end, value);
                if (result.ec != std::errc{} || result.ptr != end || !value) return false;
                if (flag == "--scoped-seconds") {
                    if (timeout_set || arg.front() == '0' || value > max_seconds) return false;
                    timeout_set = true;
                    seconds = value;
                } else if (flag == "--guest-clock-divisor") {
                    if (divisor_set || arg.front() == '0' || value > services::GuestClock::max_divisor) return false;
                    divisor_set = true;
                    guest_clock_divisor = static_cast<unsigned>(value);
                } else if (flag == "--checkpoint-after-calls" && !calls) calls = value;
                else if (flag == "--checkpoint-after-submission" && !submissions) submissions = value;
                else if (flag == "--checkpoint-before-event" && !before_event) before_event = value;
                else if (flag == "--checkpoint-observe-from" && !observe) observe = value;
                else return false;
            }
        }
        if ((shader_requests && !shader_library) || (shader_exporter && !shader_requests) ||
            (shader_store && !shader_exporter)) return false;
        if (until_submission && (enabled() || capture || gpu_directory)) return false;
        // Neither archive size profile covers the large direct-memory budget.
        if (large_mappings && (extended_mappings || enabled())) return false;
        // Checkpoints assume Unicorn with deadlines relative to the unscaled host clock.
        if (enabled() && guest_clock_divisor != 1) return false;
        implicit_session_limit = !timeout_set && argc >= 3 && argv[2] && std::string_view(argv[2]) == "--execute-session";
        return !(failure && (capture || gpu_directory)) && !(capture && gpu_directory) && int(save != nullptr) == varied + failure + initialized + !!calls + !!submissions + !!before_event + !nid.empty();
    }
};
struct Window;
int run_live_session(const char*, const std::atomic_bool&, const Checkpoints&, Backend, Window*);
}
