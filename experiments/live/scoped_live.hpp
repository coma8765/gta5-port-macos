#pragma once
#include "realtime.hpp"
#include "menu_probe.hpp"
#include "services/apr_read_budget.hpp"
#include "services/guest_clock.hpp"
#include "services/scoped_sort.hpp"
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string_view>

namespace ps5::runtime::live_profile {
struct Checkpoints {
    const char *load{}, *save{}, *capture{}, *gpu_directory{}, *command_root{};
    const char *shader_library{}, *shader_requests{}, *shader_exporter{}, *shader_store{};
    // Set only after validating a windowed Automatic installation.
    std::filesystem::path window_exporter, window_store;
    std::function<void(std::stop_token)> prepare_render;
    SessionRender render;
    uint64_t calls{}, submissions{};
    const char* rolling_dir{};
    uint64_t interval{}, keep{}, keep_bytes{};

    bool valid_rotation(bool windowed) const {
        if (!rolling_dir && !interval && !keep && !keep_bytes) return true;
        return rolling_dir && *rolling_dir && interval >= 4 && interval <= 1'000'000'000 &&
               keep && keep <= 64 && keep_bytes >= 64 && keep_bytes <= (320ull << 30) &&
               native_checkpoint && !windowed && !prepare_only && !save && !save_triggers() &&
               !menu.enabled() && !next_submission && !step_events && !stop_after_checkpoint &&
               !until_submission && !observe && !capture && !gpu_directory && !skip_draw_flips;
    }
    bool renderer_compatible{}, native_checkpoint{}, initialized{}, until_submission{}, stop_after_checkpoint{};
    uint64_t observe{};
    const char* next_submission{};
    uint64_t step_events{};

    bool valid_menu_probe() const {
        if (!menu.valid_schedule()) return false;
        if (!menu.enabled()) return true;
        return !save && !observe && !capture && !gpu_directory && !until_submission &&
               !skip_draw_flips && !next_submission && !step_events && !prepare_only &&
               !stop_after_checkpoint && !save_triggers() && native_checkpoint == bool(load);
    }
    bool valid_submission_step() const {
        if (!next_submission && !step_events) return true;
        return next_submission && step_events && load && native_checkpoint && !save && !observe &&
               !capture && !gpu_directory && !until_submission && !menu.enabled() &&
               !skip_draw_flips && !prepare_only && !stop_after_checkpoint;
    }
    bool prepare_only{}, extended_mappings{}, validate_runtime{}, large_mappings{};
    MenuProbe menu;
    bool explicit_native{};

    static constexpr uint64_t max_seconds = 1800;
    static constexpr uint64_t max_probe_seconds = 5400;
    static constexpr uint64_t default_seconds = 360;
    static constexpr uint64_t window_startup_seconds = 900;
    uint64_t skip_draw_flips{};
    uint64_t seconds = default_seconds;
    std::chrono::seconds flip_watchdog{};
    unsigned guest_clock_divisor = 1;

    // Select before automatic heap defaults obscure an explicit --extended-mappings.
    bool automatic_allocations{};
    void select_direct_allocations() {
        automatic_allocations = !extended_mappings && !large_mappings;
    }

    bool valid_seconds() const {
        return seconds && seconds <= (menu.enabled() ? max_probe_seconds : max_seconds);
    }

    bool enabled() const { return load || save || observe || rolling_dir; }
    bool observing(uint64_t completed) const {
        return stop_after_checkpoint || (observe && completed >= observe);
    }
    bool headless_only() const { return rolling_dir || next_submission || until_submission || skip_draw_flips || menu.enabled(); }
    int save_triggers() const {
        return initialized + !!calls + !!submissions;
    }
    // Only a windowed continuation may start consuming fresh host input.
    bool interactive_resume(bool windowed) const {
        return windowed && load && !save && !save_triggers() && !observe &&
               !capture && !gpu_directory && !prepare_only && !headless_only();
    }
    bool native_launch_allowed(bool automatic, bool windowed) const {
        return automatic && !explicit_native && !shader_library &&
               (!windowed || interactive_resume(windowed));
    }
    bool automatic_direct{};
    bool expanded_shader_registry() const { return automatic_direct || large_mappings; }
    services::AprReadBudget apr_read_budget() const {
        if (automatic_direct) return services::AprReadBudget::automatic;
        return large_mappings ? services::AprReadBudget::large : services::AprReadBudget::ordinary;
    }
    services::ScopedSort::Limit qsort_limit() const {
        using Limit = services::ScopedSort::Limit;
        if (automatic_direct) return Limit::automatic;
        return large_mappings ? Limit::live : Limit::standard;
    }
    void apply_automatic_defaults() {
        if (extended_mappings || large_mappings) return;
        extended_mappings = true; // Keep the expanded session heap.
        automatic_direct = true;
    }

    bool parse(int argc, char** argv, bool automatic_window = false) {
        bool timeout_set = false, divisor_set = false;
        for (int i = 3; i < argc; ++i) {
            std::string_view flag(argv[i]);
            if (flag == "--native-arm64" && !explicit_native) { explicit_native = true; continue; }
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
            if (flag == "--checkpoint-renderer-compatible" && !renderer_compatible) {
                renderer_compatible = true;
                continue;
            }
            if (flag == "--native-checkpoint" && !native_checkpoint) { native_checkpoint = true; continue; }
            if (flag == "--stop-after-checkpoint" && !stop_after_checkpoint) {
                stop_after_checkpoint = true;
                continue;
            }
            if (flag == "--checkpoint-after-init" && !initialized) { initialized = true; continue; }
            if (++i >= argc || !*argv[i]) return false;
            std::string_view arg(argv[i]);
            if (flag == "--shader-library" && !shader_library && !arg.starts_with("--")) shader_library = argv[i];
            else if (flag == "--shader-requests" && !shader_requests && !arg.starts_with("--")) shader_requests = argv[i];
            else if (flag == "--shader-exporter" && !shader_exporter && !arg.starts_with("--")) shader_exporter = argv[i];
            else if (flag == "--shader-store" && !shader_store && !arg.starts_with("--")) shader_store = argv[i];
            else if (flag == "--menu-probe-flips") {
                if (!menu.parse(arg)) return false;
            } else if (flag == "--menu-probe-buttons") {
                if (!menu.parse_buttons(arg)) return false;
            } else if (flag == "--checkpoint-save" && !save) save = argv[i];
            else if (flag == "--checkpoint-dir" && !rolling_dir && !arg.starts_with("--")) rolling_dir = argv[i];
            else if (flag == "--checkpoint-load" && !load) load = argv[i];
            else if (flag == "--gpu-capture-dir" && !gpu_directory) gpu_directory = argv[i];
            else if (flag == "--capture-next-submission" && !next_submission && !arg.starts_with("--"))
                next_submission = argv[i];
            else if (flag == "--capture-submission" && !capture) capture = argv[i];
            else if (flag == "--capture-command-root" && !until_submission && !arg.starts_with("--")) {
                command_root = argv[i];
                until_submission = true;
            } else {
                uint64_t value{};
                auto end = arg.data() + arg.size();
                auto result = std::from_chars(arg.data(), end, value);
                if (result.ec != std::errc{} || result.ptr != end || !value) return false;
                if (flag == "--skip-draw-flips") {
                    if (skip_draw_flips || value < 2 || value > 10000) return false;
                    skip_draw_flips = value;
                } else if (flag == "--scoped-seconds") {
                    if (timeout_set || arg.front() == '0') return false;
                    timeout_set = true;
                    seconds = value;
                } else if (flag == "--guest-clock-divisor") {
                    if (divisor_set || arg.front() == '0' || value > services::GuestClock::max_divisor) return false;
                    divisor_set = true;
                    guest_clock_divisor = static_cast<unsigned>(value);
                } else if (flag == "--checkpoint-after-calls" && !calls) calls = value;
                else if (flag == "--checkpoint-every-calls" && !interval) interval = value;
                else if (flag == "--checkpoint-keep" && !keep) keep = value;
                else if (flag == "--checkpoint-keep-bytes" && !keep_bytes) keep_bytes = value;
                else if (flag == "--step-events" && !step_events) step_events = value;
                else if (flag == "--checkpoint-after-submission" && !submissions) submissions = value;
                else if (flag == "--checkpoint-observe-from" && !observe) observe = value;
                else return false;
            }
        }
        if ((shader_requests && !shader_library) || (shader_exporter && !shader_requests) ||
            (shader_store && !shader_exporter)) return false;
        // The menu flag may follow the deadline on the command line.
        if (!valid_seconds()) return false;
        if (skip_draw_flips && (menu.enabled() || until_submission || enabled() || capture ||
                                gpu_directory || shader_library)) return false;
        if (!valid_menu_probe()) return false;
        if (until_submission && (enabled() || capture || gpu_directory)) return false;
        // The archive does not cover the large direct-memory budget.
        if (large_mappings && (extended_mappings || enabled())) return false;
        if (!valid_rotation(automatic_window)) return false;
        if (!valid_submission_step()) return false;
        if (renderer_compatible && (!native_checkpoint || automatic_window || stop_after_checkpoint))
            return false;
        if (native_checkpoint != bool(load || save || rolling_dir)) return false;
        // A replay observation covers the whole prefix of one fresh execution.
        if (stop_after_checkpoint && (!save || load || observe)) return false;
        if (native_checkpoint && (explicit_native || extended_mappings || large_mappings ||
                                  capture || shader_library)) return false;
        // Checkpoint deadlines are relative to the unscaled host clock.
        if (enabled() && guest_clock_divisor != 1) return false;
        if ((capture && gpu_directory) ||
            int(save != nullptr) != save_triggers()) return false;
        // Give interactive guest initialization extra time only until the first surface flip.
        const bool interactive = automatic_window && !timeout_set && !enabled() && !headless_only() &&
                                 !validate_runtime && !capture && !gpu_directory && guest_clock_divisor == 1;
        flip_watchdog = std::chrono::seconds(interactive ? default_seconds : 0);
        if (interactive) seconds = window_startup_seconds;
        return true;
    }
};
struct Window;
int run_live_session(const char*, const std::atomic_bool&, const Checkpoints&, Window*,
                     std::string_view selected = {});
}
