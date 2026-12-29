#ifdef PS5_ARM_OUTER_CLOCK
#include "cold_report.hpp"
#endif
#include "live.hpp"
#include "window.hpp"
#include "window_audio.hpp"
#include "window_shader_config.hpp"
#include "ps5/cpu.hpp"
#include "scoped_live.hpp"
#include "gpu_launch.hpp"
#include "fex_defaults.hpp"
#include "progression.hpp"
#include "realtime_launch.hpp"
#include "macos/runtime_worker.hpp"
#include "runtime/submission_registration.hpp"
#include "runtime/selected_executable.hpp"
#include <fcntl.h>
#ifdef PS5_SSH_BENCH
#include <mach-o/dyld.h>
#endif
#include "../gpu/diagnostics.hpp"
#include "../gpu/save.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <sstream>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <optional>
#include <pthread/qos.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <unicorn/unicorn.h>

extern const char live_build_id[];

extern char** environ;
namespace {
static_assert(std::atomic_bool::is_always_lock_free);
std::atomic_bool interrupted{};
void interrupt(int) { interrupted = 1; }

// Keep qualification outside the guest deadline. Local Release launches may
// reuse an exact verified qualification. Reserve stdout for the local report.
bool qualify(bool pad, bool correctness_only) {
    if (std::string_view(LIVE_CONFIG) != "Release" ||
        (uc_version(nullptr, nullptr) >> 8) != 0x020104) return false;
    std::string id = live_build_id, controls = LIVE_CONTROLS;
#ifdef PS5_SSH_BENCH
    char path[PATH_MAX];
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size)) return false;
    const auto root = std::filesystem::canonical(path).parent_path();
    std::string python = "/usr/bin/python3", script = (root / "tests/cpu/serialized.py").string();
    std::string build = root.string();
#else
    std::string python = LIVE_PYTHON, script = LIVE_SCRIPT, build = LIVE_BUILD;
#endif
    char correctness[] = "--correctness-only";
    char* args[] = {python.data(), script.data(), build.data(), id.data(), controls.data(),
                    correctness_only ? correctness : nullptr, nullptr};
    // Qualification runs independent control images. Do not mutate the
    // parent's environment while the window is live.
    std::vector<char*> controls_env;
    if (ps5::runtime::static_selection_enabled()) {
        for (auto** item = environ; *item; ++item)
            if (!std::string_view(*item).starts_with("PS5_EXPERIMENT_ARM_STATIC="))
                controls_env.push_back(*item);
        controls_env.push_back(nullptr);
    }
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) return false;
    pid_t child{};
    bool started = (!pad || !posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0)) &&
        !posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO) &&
        !posix_spawn(&child, python.c_str(), &actions, nullptr, args,
                     controls_env.empty() ? environ : controls_env.data());
    posix_spawn_file_actions_destroy(&actions);
    if (!started) return false;
    int status{};
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR) return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

ps5::runtime::live_profile::RealtimeOptions realtime_options(
        int argc, char** argv, const ps5::runtime::live_profile::GpuLaunch& launch, bool window) {
    ps5::runtime::live_profile::RealtimeOptions options;
    options.shader_library = launch.library;
    std::optional<bool> shader_prep;
    bool frame_limit_set = false, lag_set = false;
    for (int index = launch.first_option; index < argc; ++index) {
        const std::string_view option{argv[index]};
        if (option == "--headless-audio" && !options.headless_audio) {
            options.headless_audio = true;
        } else if (!lag_set && (option == "--experimental-frame-lag=0" ||
                               option == "--experimental-frame-lag=1" || option == "--cross-frame")) {
            options.frame_lag = option != "--experimental-frame-lag=0";
            lag_set = true;
            if (options.frame_lag && !options.async_gpu) throw std::invalid_argument("conflicting_gpu_options");
        } else if (option == "--sync-gpu" && options.async_gpu && !(lag_set && options.frame_lag)) {
            options.async_gpu = false;
            options.frame_lag = false;
        } else if (option == "--no-worker-optimizations" && options.worker_optimizations) {
            options.worker_optimizations = false;
        } else if (option == "--pad-stdin" && !options.pad_stdin) {
            options.pad_stdin = true;
        } else if (option == "--realtime-frames" && !frame_limit_set && index + 1 < argc) {
            const std::string_view value{argv[++index]};
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, options.frames);
            if (parsed.ec != std::errc{} || parsed.ptr != end || !options.frames)
                throw std::invalid_argument("invalid_realtime_frame_limit");
            frame_limit_set = true;
        } else if ((option == "--experimental-shader-prep" || option == "--no-shader-prep") &&
                   !shader_prep.has_value()) {
            shader_prep = option != "--no-shader-prep";
        } else if (option == "--shader-store" && options.shader_store.empty() &&
                   index + 1 < argc && std::filesystem::path(argv[index + 1]).is_absolute()) {
            options.shader_store = argv[++index];
        } else if (option == "--shader-exporter" && options.shader_exporter.empty() &&
                   index + 1 < argc && *argv[index+1] && !std::string_view(argv[index+1]).starts_with("--")) {
            options.shader_exporter = ps5::runtime::live_profile::explicit_window_exporter(argv[++index], argv[1]);
        } else if (option == "--shader-requests" && options.shader_requests.empty() &&
                   index + 1 < argc && *argv[index + 1] &&
                   !std::string_view(argv[index + 1]).starts_with("--")) {
            options.shader_requests = argv[++index];
        } else if (option == "--trace-menu" && options.menu_trace.empty() && index + 1 < argc &&
                   *argv[index + 1] && !std::string_view(argv[index + 1]).starts_with("--")) {
            options.menu_trace = argv[++index];
        } else if (option == "--benchmark-neutral" && !options.benchmark_neutral) {
            options.benchmark_neutral = true;
        } else if (option == "--realtime-samples" && options.sample_directory.empty() &&
                   index + 1 < argc && *argv[index + 1] &&
                   !std::string_view(argv[index + 1]).starts_with("--")) {
            options.sample_directory = argv[++index];
        } else if ((option == "--benchmark-advance" || option == "--benchmark-record") &&
                   !options.benchmark_advance) {
            options.benchmark_advance = true;
            options.benchmark_record = option == "--benchmark-record";
        } else if (option == "--compact-readbacks" && !options.compact_readbacks) {
            options.compact_readbacks = true;
        } else if (option == "--realtime-gameplay" && options.gameplay_directory.empty() &&
                   index + 1 < argc && *argv[index + 1] &&
                   !std::string_view(argv[index + 1]).starts_with("--")) {
            options.gameplay_directory = argv[++index];
        } else if (option == "--long-frame-after" && !options.extended_after && index + 1 < argc) {
            const std::string_view value{argv[++index]};
            ps5::gpu::Word sequence{};
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), sequence);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || !sequence)
                throw std::invalid_argument("invalid_long_frame_sequence");
            options.extended_after = sequence;
        } else {
            throw std::invalid_argument("invalid_realtime_option");
        }
    }
    if (options.benchmark_neutral && (options.menu_trace.empty() || !options.benchmark_advance || options.benchmark_record))
        throw std::invalid_argument("invalid_neutral_trace_configuration");
    if ((!options.gameplay_directory.empty() && (!options.headless_audio || options.pad_stdin)) ||
        ((options.extended_after || options.compact_readbacks || options.benchmark_advance) && options.gameplay_directory.empty()))
        throw std::invalid_argument("invalid_realtime_gameplay_configuration");
    options.prepare_shaders = ps5::runtime::live_profile::shader_preparation(
        options.worker_optimizations, !options.shader_exporter.empty(),
        window && options.shader_requests.empty(), shader_prep);
    return options;
}

}
namespace ps5::runtime::live_profile {
// Serialize from the same bytes written by --capture-submission. Extra
// receipt fields remain compatible with the ordered replay registration input.
std::string registration_receipt(const ps5::runtime::Result& result, std::span<const uint8_t> bytes) {
    const auto& registration = result.submission_registration;
    if (!registration) return R"({"status":"registration_not_observed"})";

    std::ostringstream out;
    try {
        const auto& capture = *result.submission_for_file();
        const auto decoded = ps5::runtime::decode_dynamic_frame_metadata(capture);
        if (!decoded.frame) return R"({"status":"frame_not_decoded"})";
        const auto& frame = *decoded.frame;
        const auto attachment = ps5::runtime::match_registered_attachment(frame, *registration);
        std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> digest{};
        CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest.data());
        const bool legacy = !registration->start && registration->addresses.size() == 2;
        out << R"({"status":"matched","version":)" << (legacy ? 1 : 2)
            << R"(,"capture_sha256":")" << std::hex << std::setfill('0');
        for (const auto byte : digest) out << std::setw(2) << unsigned(byte);
        out << std::dec << R"(","queue":)" << capture.queue_id
            << R"(,"sequence":)" << capture.sequence << R"(,"submit_pc":)" << capture.submit_pc
            << R"(,"dcb_address":)" << capture.commands.address
            << R"(,"dcb_words":)" << capture.commands.words.size()
            << R"(,"handle":)" << registration->handle << R"(,"slot":)" << frame.flip.buffer;
        if (!legacy) out << R"(,"slot_start":)" << registration->start;
        out << R"(,"slot_addresses":[)";
        for (size_t i = 0; i < registration->addresses.size(); ++i)
            out << (i ? "," : "") << registration->addresses[i];
        out << R"(],"flip_packet_word_offset":)" << frame.flip.offset
            << R"(,"attachment_draw_word_offset":)" << attachment.draw_offset
            << R"(,"address":)" << attachment.surface.address << R"(,"width":)" << attachment.surface.width
            << R"(,"height":)" << attachment.surface.height
            << R"(,"row_bytes":)" << attachment.surface.width * 4;
        if (result.submission_suspend_after)
            out << R"(,"queue_initial_state":"after_suspend","suspend_after_sequence":)"
                << *result.submission_suspend_after;
        out << '}';
    } catch (const ps5::gpu::Error& error) {
        out << R"({"status":"rejected","reason":)" << std::quoted(error.reason) << '}';
    }
    return out.str();
}

}
namespace {
using ps5::runtime::live_profile::registration_receipt;

void print(const ps5::runtime::LiveReport& report, const char* file_status = "none",
           std::optional<bool> user_initiated = {}, std::string_view receipt = {}) {
    const auto& r = report.result;
    auto number = [](std::optional<uint64_t> n) { return n ? std::to_string(*n) : "null"; };
    auto reason = r.reason;
    if (reason.empty() || reason.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:.#+/-") != reason.npos)
        reason = "runtime_error";
    std::cout << std::boolalpha
              << R"({"schema_version":1,"track":"live","executed":)" << r.executed
              << R"(,"init_env_returned":)" << r.init_env_returned
              << R"(,"submissions_returned":)" << r.submissions_returned
              << R"(,"frame_budget_renewals":)" << r.frame_budget_renewals
              << R"(,"frame_counter_delta":)" << r.frame_counter_delta
              << R"(,"gpu_backend_us":)" << r.gpu_backend_us
              << R"(,"atexit_returns":)" << r.atexit_returns
              << R"(,"callbacks_returned":)" << r.callbacks_returned
              << R"(,"dt_init_entered":)" << r.dt_init_entered
              << R"(,"dt_init_returned":)" << r.dt_init_returned
              << R"(,"constructors_returned":)" << r.constructors_returned
              << R"(,"constructor_services":)" << r.constructor_services
              << R"(,"main_entered":)" << r.main_entered
              << R"(,"game_intent_returned":)" << r.game_intent_returned
              << R"(,"video_out_handle":)" << number(r.video_out_handle)
              << R"(,"user_service_priority":)" << number(r.user_service_priority)
              << R"(,"pad_initialized":)" << r.pad_initialized
              << R"(,"initial_user":)" << number(r.initial_user)
              << R"(,"pad_handle":)" << number(r.pad_handle)
              << R"(,"slot":)" << number(r.slot)
              << R"(,"provider":)" << std::quoted(r.target_identity ? r.target_identity->module.value_or("") : "")
              << R"(,"pad_info_returned":)" << r.pad_info_returned
              << R"(,"copied":)" << r.copied
              << R"(,"ngs2_loaded":)" << r.ngs2_loaded
              << R"(,"ngs2_queried":)" << r.ngs2_queried
              << R"(,"allocation":)" << number(r.allocation)
              << R"(,"ngs2_handle":)" << number(r.ngs2_handle)
              << R"(,"sampler_queried":)" << r.sampler_queried
              << R"(,"sampler_handle":)" << number(r.sampler_handle)
              << R"(,"verified_prefixes":)" << report.verified_prefixes
              << R"(,"prefix_dispatches":)" << report.prefix_dispatches
              << R"(,"submixer_queried":)" << r.submixer_queried
              << R"(,"submixer_handle":)" << number(r.submixer_handle)
              << R"(,"rack_info_returned":)" << r.rack_info_returned
              << R"(,"voice_returns":)" << r.voice_returns
              << R"(,"voice_controls":)" << r.voice_controls
              << R"(,"reverb_queried":)" << r.reverb_queried
              << R"(,"reverb_handle":)" << number(r.reverb_handle)
              << R"(,"voice_playing":)" << r.voice_playing
              << R"(,"mastering_queried":)" << r.mastering_queried
              << R"(,"mastering_handle":)" << number(r.mastering_handle)
              << R"(,"thread_status":)" << number(r.thread_status)
              << R"(,"save_data_initialized":)" << r.save_data_initialized
              << R"(,"common_initialized":)" << r.common_initialized
              << R"(,"save_dialog_initialized":)" << r.save_dialog_initialized
              << R"(,"save_dialog_loaded":)" << r.save_dialog_loaded
              << R"(,"uds_registered":)" << r.uds_registered
              << R"(,"agc_initialized":)" << r.agc_initialized
              << R"(,"video_buffers_registered":)" << r.video_buffers_registered
              << R"(,"play_events":)" << r.play_events
              << R"(,"main_services":)" << r.main_services
              << R"(,"texture_source_released":)" << report.texture_source_released
              << R"(,"continued_libc_calls":)" << r.continued_libc_calls
              << R"(,"continued_shader_calls":)" << r.continued_shader_calls
              << R"(,"continued_platform_calls":)" << r.continued_platform_calls
              << R"(,"headless_audio_calls":)" << r.headless_audio_calls
              << R"(,"pad_feedback_calls":)" << r.pad_feedback_calls
              << R"(,"created_pixel_shaders":)" << r.created_pixel_shaders
              << R"(,"continued_texture_calls":)" << r.continued_texture_calls
              << R"(,"continued_texture_rows":)" << r.continued_texture_rows
              << R"(,"decoded_streams":)" << r.decoded_streams
              << R"(,"joined_workers":)" << r.joined_workers
              << R"(,"continued_texture_uploads":)" << r.continued_texture_uploads
              << R"(,"verified":)" << report.verified
              << R"(,"last_stage":)" << std::quoted(r.stage)
              << R"(,"reason":)" << std::quoted(reason)
              << R"(,"module":)" << std::quoted(r.module)
              << R"(,"relative":)" << report.relative << R"(,"eager":)" << report.eager
              << R"(,"plt":)" << report.lazy << R"(,"deferred":)" << report.deferred
              << R"(,"dispatch_count":)" << r.dispatches
              << R"(,"execution_slices":)" << r.execution_slices
              << R"(,"elapsed_us":)" << r.elapsed_us << R"(,"post_join":)";
    ps5::runtime::write_post_join(std::cout, r.post_join);
    std::cout
              << R"(,"source_unchanged":)" << (report.unchanged ? (*report.unchanged ? "true" : "false") : "null")
              << R"(,"fault_address":)" << number(r.exit.fault_address)
              << R"(,"guest_pc":)" << (r.executed ? std::to_string(r.exit.trap_pc ?
                  r.exit.trap_pc : r.exit.state.rip) : "null")
              << R"(,"resume_pc":)" << (r.target.empty() ? "null" : std::to_string(r.exit.state.rip))
              << R"(,"return_pc":)" << number(r.return_pc)
              << R"(,"target":)";
    if (r.target.empty()) std::cout << "null";
    else std::cout << std::quoted(r.target);
    if (user_initiated.has_value())
        std::cout << R"(,"user_initiated_qos":)" << *user_initiated;
    if (r.target_identity) {
        const auto& regs = r.exit.state;
        std::cout << R"(,"rsp":)" << regs.rsp
                  << R"(,"arguments":[)" << regs.rdi << ',' << regs.rsi << ',' << regs.rdx
                  << ',' << regs.rcx << ',' << regs.r8 << ',' << regs.r9 << ']';
    }
    if (const auto& checkpoint = r.service_checkpoint) {
        const auto& callers = checkpoint->caller_returns;
        std::cout << R"(,"service_checkpoint":{"preceding_submission":)" << checkpoint->preceding_submission
                  << R"(,"caller_returns":[)" << callers[0] << ',' << callers[1] << ',' << callers[2]
                  << ',' << callers[3] << R"(],"save_mount_mode":)" << number(checkpoint->save_mount_mode);
        if (const auto& command = checkpoint->voice_command)
            std::cout << R"(,"voice_command":[)" << (*command)[0] << ',' << (*command)[1]
                      << ',' << (*command)[2] << ',' << (*command)[3] << ']';
        std::cout << '}';
    }
    if (const auto& mount = r.continuing_save_mount_result)
        std::cout << R"(,"continuing_save_mount":{"mode":)" << (*mount)[0]
                  << R"(,"status":)" << (*mount)[1] << '}';
    const char* status = r.dynamic_frame
        ? (r.dynamic_frame->decoded ? "frame_decoded" : "rejected")
        : (r.graphics_error ? "rejected" : r.submission ? "decoded" : "not_reached");
    std::cout << R"(,"graphics_submission":)" << std::quoted(status)
              << R"(,"capture_file":)" << std::quoted(file_status);
    if (!receipt.empty()) std::cout << R"(,"submission_registration":)" << receipt;
    if (r.dynamic_frame) {
        const auto& frame = *r.dynamic_frame;
        std::cout << R"(,"frame_decoded":)" << frame.decoded
                  << R"(,"frame_draws":)" << frame.draws
                  << R"(,"frame_dispatches":)" << frame.dispatches
                  << R"(,"frame_events":)" << frame.events
                  << R"(,"frame_has_flip":)" << bool(frame.frame)
                  << R"(,"frame_has_rendering_wait":)"
                  << bool(frame.frame && frame.frame->rendering_wait)
                  << R"(,"frame_accepted":)" << frame.accepted
                  << R"(,"frame_completed":)" << frame.completed
                  << R"(,"frame_rendered":)" << frame.rendered
                  << R"(,"frame_presented":)" << frame.presented;
        if (frame.geometry_reason)
            std::cout << R"(,"frame_geometry_reason":)" << std::quoted(frame.geometry_reason);
        if (frame.first_draw_scalar_reason)
            std::cout << R"(,"first_draw_scalar_reason":)" << std::quoted(frame.first_draw_scalar_reason);
        if (frame.fragment_phase_prefix_reason)
            std::cout << R"(,"frame_fragment_phase_prefix_reason":)" << std::quoted(frame.fragment_phase_prefix_reason);
        if (frame.frame_descriptor_reason)
            std::cout << R"(,"frame_descriptor_reason":)" << std::quoted(frame.frame_descriptor_reason);
        if (frame.frame_descriptor_ranges)
            std::cout << R"(,"frame_descriptor_ranges":)" << *frame.frame_descriptor_ranges;
        if (frame.reason)
            std::cout << R"(,"frame_reason":)" << std::quoted(frame.reason);
    }
    if (r.pixel_writer_rejection)
        std::cout << R"(,"pixel_writer_rejection":)" << std::quoted(r.pixel_writer_rejection);
    ps5::runtime::write_event_caller_rejection(std::cout, r);
    ps5::runtime::write_sampler_handoff(std::cout, r);
    ps5::runtime::write_post_sampler_copy(std::cout, r);
    if (r.uc_copy_contract) {
        const auto& checks = r.restore_checks;
        auto status_of = [](std::optional<bool> check) {
            return !check ? "unavailable" : *check ? "match" : "mismatch";
        };
        std::cout << R"(,"uc_copy_contract":)" << std::quoted(r.uc_copy_contract)
                  << R"(,"stream_restore_active":)" << checks.stream_restore
                  << R"(,"next_pass_present":)" << checks.next
                  << R"(,"pending_context_present":)" << checks.pending
                  << R"(,"restore_context":)" << std::quoted(status_of(checks.context))
                  << R"(,"restore_wrapper":)" << std::quoted(status_of(checks.wrapper))
                  << R"(,"restore_command_buffer":)" << std::quoted(status_of(checks.command_buffer))
                  << R"(,"uc_copy_source":)" << std::quoted(status_of(checks.source))
                  << R"(,"restore_target":)" << std::quoted(status_of(checks.target))
                  << R"(,"uc_topology_state":)" << std::quoted(status_of(checks.topology))
                  << R"(,"uc_pixel_topology_state":)" << std::quoted(status_of(checks.pixel_topology))
                  << R"(,"uc_pixel_helper_return":)" << std::quoted(status_of(checks.pixel_helper_return))
                  << R"(,"uc_pixel_packet_bytes":)" << std::quoted(status_of(checks.pixel_packet_bytes))
                  << R"(,"uc_pixel_packet_end":)" << std::quoted(status_of(checks.pixel_packet_end));
    }
    if (r.draw_inputs) {
        const auto& inputs = *r.draw_inputs;
        std::cout << R"(,"draw_input_capture":)" << std::quoted(inputs.enriched ? "captured" : "unavailable");
        if (inputs.reason)
            std::cout << R"(,"draw_input_reason":)" << std::quoted(inputs.reason);
        if (inputs.enriched)
            std::cout << R"(,"capture_resource_count":)" << inputs.enriched->resources.size();
        if (inputs.backing_error) {
            std::cout << R"(,"sampled_backing_error":{"mode":"runtime")";
            ps5::gpu::diagnostic_fields(std::cout, *inputs.backing_error);
            std::cout << "}";
        }
    }
    if (r.submission) {
        const auto& capture = *r.submission;
        std::cout << R"(,"graphics_source":)" << std::quoted(
                      capture.origin == ps5::gpu::Origin::live ? "live" : "generated")
                  << R"(,"queue_id":)" << capture.queue_id
                  << R"(,"sequence":)" << capture.sequence
                  << R"(,"submit_pc":)" << capture.submit_pc
                  << R"(,"command_words":)" << capture.commands.words.size()
                  << R"(,"resource_count":)" << capture.resources.size();
    } else if (r.graphics_error) {
        const auto& error = *r.graphics_error;
        if (error.queue_id) std::cout << R"(,"queue_id":)" << error.queue_id;
        if (error.draw_index) std::cout << R"(,"sequence":)" << *error.draw_index + 1;
        if (error.submit_pc) std::cout << R"(,"submit_pc":)" << error.submit_pc;
    }
    if (r.graphics_error) {
        std::cout << R"(,"graphics_error":{"mode":"runtime")";
        ps5::gpu::diagnostic_fields(std::cout, *r.graphics_error);
        std::cout << "}";
    }
    std::cout << "}\n" << std::flush;
}
}

static int launch_live(int argc, char** argv, ps5::runtime::live_profile::Window* window) {
    using namespace std::literals;
    using ps5::runtime::LiveMode;
    namespace profile = ps5::runtime::live_profile;
#ifdef PS5_ARM_OUTER_CLOCK
    ps5::runtime::ColdReport cold_report;
#endif
    std::signal(SIGINT, interrupt);
    const auto selected = ps5::runtime::take_selected_executable();
    const auto caps = profile::cpu_capabilities(std::getenv);
    auto prepare_cpu = [&](const profile::CpuPlan& plan, bool pad, bool correctness_only) {
        if (ps5::runtime::static_selection_enabled()) {
            const char* checked_plan = std::getenv("PS5_FEX_CHECKED_PLAN");
            if (ps5::runtime::cold_selection_enabled() || (checked_plan && *checked_plan)) {
                std::cerr << "reason=arm_static_configuration\n";
                return 2;
            }
            if (plan.arm_runtime != profile::ArmRuntime::required || !ps5::cpu::arm_runtime_available()) {
                std::cerr << "reason=arm_static_owner_unavailable\n";
                return 2;
            }
        }
        if (const auto* conflict = profile::arm_runtime_conflict(plan, std::getenv)) {
            std::cerr << "reason=arm_runtime_configuration option=" << conflict->name
                      << " expected=" << conflict->value;
            if (conflict->diagnostic) std::cerr << '|' << conflict->diagnostic;
            std::cerr << '\n';
            return 2;
        }
        if (!qualify(pad, correctness_only) || interrupted) {
            ps5::runtime::LiveReport blocked;
            blocked.result.reason = interrupted ? "cancelled" : "backend_unqualified";
            print(blocked);
            return 1;
        }
        if (!profile::configure_arm_runtime(plan, std::getenv,
                [](const char* name, const char* value) { return ::setenv(name, value, 0) == 0; }) ||
            !profile::configure_primary_fex(
                plan, std::getenv, [](const char* name) { return ::setenv(name, "1", 0) == 0; })) {
            std::cerr << "reason=fex_defaults_failed\n";
            return 1;
        }
        return 0;
    };
    profile::GpuLaunch launch;
    profile::RealtimeOptions realtime_config;
    try {
        const std::string_view mode = argc >= 3 ? argv[2] : "";
        const bool automatic = argc >= 2 && !std::string_view(argv[1]).starts_with("--") &&
                               (argc == 2 || mode == "--auto");
        if (mode == "--prepare-session") {
            if (argc != 3 || window) return 2;
            profile::Checkpoints options;
            options.prepare_only = options.extended_mappings = true;
            return profile::run_live_session(argv[1], interrupted, options, ps5::runtime::Backend::unicorn, nullptr, selected);
        }
        if (automatic || mode == "--execute-session" || mode == "--execute-scoped") {
            profile::Checkpoints options;
            if (!options.parse(argc, argv, automatic && window != nullptr) || (window && options.headless_only())) {
                std::cerr << "usage: ps5_live IMAGE " << mode << " [--shader-library DIR [--shader-requests NEW_DIR [--shader-exporter DIR [--shader-store DIR]]]] [--stop-after-first-submission | --skip-draw-flips N | --menu-probe-flips A,B,C] [--scoped-seconds 1..1800 (1..5400 with --menu-probe-flips)] [--guest-clock-divisor 1..32 (no checkpoints above 1)] [--native-arm64 | --unicorn | --unset-experimental-arm64-batching | --experimental-fexcore | --experimental-arm64-batching | --experimental-native-blocks (checkpoints support plain Unicorn and explicit checked FEX)] [--validate-runtime] [--extended-mappings | --large-mappings (8 GiB, no checkpoints)] [--capture-submission FILE | --gpu-capture-dir NEW_DIR] "
                             "[--native-checkpoint (--auto only, window requires load-only)] [--checkpoint-load FILE] [--checkpoint-observe-from COUNT] "
                             "[--checkpoint-save NEW_FILE (--checkpoint-after-init | "
                             "--checkpoint-after-calls COUNT | --checkpoint-before-import NID | "
                             "--checkpoint-after-submission COUNT | --checkpoint-on-varied-flip | --checkpoint-before-event NUMBER | "
                             "--checkpoint-before-failure)]\n";
                return 2;
            }
            if (options.native_checkpoint && !options.native_launch_allowed(automatic, window != nullptr))
                throw std::invalid_argument("native_checkpoint_requires_auto_and_window_load_only");
            if (automatic) {
                options.select_direct_allocations();
                std::error_code ec;
                const auto status = std::filesystem::symlink_status(argv[1], ec);
                if (ec || !(std::filesystem::is_regular_file(status) || std::filesystem::is_directory(status))) {
                    std::cerr << "reason=invalid_source\n";
                    return 1;
                }
                options.apply_automatic_defaults();
            }
            const auto plan = profile::select_cpu(options.request, caps,
                profile::scoped_requirements(options.legacy_checkpoint()));
            if (options.native_checkpoint && (plan.backend != ps5::runtime::Backend::fex ||
                plan.arm_runtime != profile::ArmRuntime::required || !plan.primary_defaults))
                throw std::invalid_argument("native_checkpoint_requires_arm_owner");
            if (int status = prepare_cpu(plan, false, true)) return status;
            if (options.shader_library || (automatic && !options.legacy_checkpoint() && !options.skip_draw_flips)) {
                profile::RealtimeOptions shaders;
                shaders.shader_library = options.shader_library ? std::filesystem::path(options.shader_library)
                    : std::filesystem::path(LIVE_BUILD).parent_path() / "optimized";
                shaders.shader_exporter = profile::automatic_window_exporter(
                    automatic, window != nullptr, options.enabled(), options.shader_library != nullptr,
                    std::getenv("PS5_WINDOW_SHADER_EXPORTER"), std::getenv("METAL_BIN_DIR"), argv[1]);
                if (!shaders.shader_exporter.empty())
                    shaders.shader_store = std::filesystem::path(LIVE_BUILD) / ".window-shader-store";
                if (options.shader_requests) shaders.shader_requests = options.shader_requests;
                if (options.shader_exporter)
                    shaders.shader_exporter = profile::explicit_window_exporter(options.shader_exporter, argv[1]);
                if (options.shader_store) shaders.shader_store = options.shader_store;
                shaders.prepare_shaders = !shaders.shader_exporter.empty();
                shaders.async_gpu = false;
                shaders.window = window;
                options.render = profile::session_renderer(std::move(shaders));
            }
            return profile::run_live_session(argv[1], interrupted, options, plan.backend, window, selected);
        }
        launch = profile::select_launch(argc, argv, LIVE_BUILD, caps);
        if (launch.realtime) realtime_config = realtime_options(argc, argv, launch, window != nullptr);
    } catch (const std::invalid_argument& error) {
        std::cerr << "reason=" << error.what() << '\n';
        return 2;
    }
    if (!realtime_config.shader_store.empty() && !realtime_config.prepare_shaders) return 2;
    if (!realtime_config.shader_exporter.empty() && ((!window && realtime_config.gameplay_directory.empty()) || realtime_config.shader_requests.empty()))
        return 2;
    if (window) {
        if (!launch.realtime || realtime_config.pad_stdin || !realtime_config.gameplay_directory.empty())
            return 2;
        realtime_config.window = window;
        if (std::find(argv + launch.first_option, argv + argc, std::string_view("--realtime-frames")) == argv + argc)
            realtime_config.frames = 1'000'000;
    }
    if (launch.legacy) {
        // Remove only the selector, preserving the original positional parser and argv terminator.
        std::move(argv + 4, argv + argc + 1, argv + 3);
        --argc;
    }
    const bool realtime = launch.realtime;
    std::optional<ps5::gpu::Word> extended_after;
    if (!realtime && argc == 10 && std::string_view(argv[8]) == "--long-frame-after") {
        const std::string_view sequence = argv[9];
        ps5::gpu::Word value{};
        const auto parsed = std::from_chars(sequence.data(), sequence.data() + sequence.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != sequence.data() + sequence.size() || !value) {
            std::cerr << "reason=invalid_long_frame_sequence\n";
            return 2;
        }
        extended_after = value;
        argc -= 2;
    }
    const bool step_input = !realtime && argc == 8 && std::string_view(argv[7]) == "--step-input" &&
                            std::string_view(argv[6]) == "--headless-audio";
    const bool headless_audio = step_input || (!realtime && argc == 7 && std::string_view(argv[6]) == "--headless-audio");
    const bool progression = !realtime && (argc == 6 || headless_audio) && std::string_view(argv[3]) == "--dynamic-agc" &&
                             std::string_view(argv[4]) == "--continue-submissions";
    const bool capture = (argc == 5 && std::string_view(argv[3]) == "--capture-submission") ||
                         (argc == 6 && std::string_view(argv[3]) == "--dynamic-agc" &&
                          std::string_view(argv[4]) == "--capture-submission");
    const bool pad = realtime_config.pad_stdin || (argc == 4 && std::string_view(argv[3]) == "--pad-stdin");
    const bool runtime = argc == 4 && std::string_view(argv[3]) == "--runtime-stdin";
    const bool dynamic_agc = realtime || progression || (argc == 4 && std::string_view(argv[3]) == "--dynamic-agc") ||
                             (argc == 6 && std::string_view(argv[3]) == "--dynamic-agc" &&
                              std::string_view(argv[4]) == "--capture-submission");
    const char* capture_file = argc == 6 ? argv[5] : argc == 5 ? argv[4] : nullptr;
    const std::string_view flag = (argc == 3 || capture || pad || runtime || dynamic_agc) ? argv[2] : "";
    using ps5::runtime::live_profile::options;
    const auto option = std::ranges::find(options, flag, &ps5::runtime::LiveOption::flag);
    if (option == std::end(options) || (extended_after && !step_input)) {
        std::cerr << "usage: ps5_live IMAGE [--auto [OPTIONS] | --prepare-session]\n       ps5_live IMAGE (--execute-session | --execute-scoped) [--shader-library DIR [--shader-requests NEW_DIR [--shader-exporter DIR [--shader-store DIR]]]] [--stop-after-first-submission | --skip-draw-flips N | --menu-probe-flips A,B,C] [--scoped-seconds 1..1800 (1..5400 with --menu-probe-flips)] [--guest-clock-divisor 1..32 (no checkpoints above 1)] [--native-arm64 | --unicorn | --unset-experimental-arm64-batching | --experimental-fexcore | --experimental-arm64-batching | --experimental-native-blocks (checkpoints support plain Unicorn and explicit checked FEX)] [--validate-runtime] [--extended-mappings | --large-mappings (8 GiB, no checkpoints)] [--capture-submission NEW_FILE | --gpu-capture-dir NEW_DIR]\n       ps5_live IMAGE MODE [--unicorn | --experimental-fexcore | --experimental-fexcore-aot | --experimental-rosetta | --experimental-arm64-batching | --unset-experimental-arm64-batching | --experimental-native-blocks] [--capture-submission NEW_FILE | --dynamic-agc --continue-submissions NEW_DIR [--headless-audio [--step-input [--long-frame-after SEQUENCE]]] | --pad-stdin | --runtime-stdin | --dynamic-agc]\nAvailable modes\n";
        std::cerr << "  --execute-launch [--unicorn | --experimental-fexcore | --experimental-fexcore-aot | --experimental-rosetta | --experimental-arm64-batching | --unset-experimental-arm64-batching | --experimental-native-blocks] [--shader-library DIR | --experimental-realtime DIR] [--shader-requests NEW_DIR] [--realtime-frames N] [--realtime-samples NEW_DIR] [--trace-menu NEW_DIR] [--benchmark-neutral] [--experimental-frame-lag=0|1] [--sync-gpu] [--no-worker-optimizations] [--no-shader-prep] [--headless-audio] [--pad-stdin]\n";
        std::cerr << "  --window IMAGE --execute-launch [--unicorn | --experimental-fexcore] --shader-library DIR [--headless-audio] [--shader-requests NEW_DIR --shader-exporter DIR] [--shader-store ABS_DIR | --no-shader-prep] [--trace-menu NEW_DIR] [--realtime-frames N]\n";
        std::cerr << "    --headless-audio --realtime-gameplay NEW_DIR [--compact-readbacks] [--benchmark-advance | --benchmark-record] [--long-frame-after SEQUENCE]\n";
        std::cerr << "  --execute-launch [--unicorn | --experimental-fexcore | --experimental-fexcore-aot | --experimental-rosetta | --experimental-arm64-batching | --unset-experimental-arm64-batching | --experimental-native-blocks] --legacy-gpu-support [original launch options]\n";
        for (const auto& item : options) std::cerr << "  " << item.flag << '\n';
        return 2;
    }
    const auto mode = option->mode;
    bool execute = !preparation_only(mode);
    if (capture && !execute) return 2;
    if (dynamic_agc && (mode != LiveMode::launch || !execute)) return 2;
    ps5::runtime::Limits limits;
    limits.backend = launch.cpu.backend;
    std::shared_ptr<ps5::macos::RuntimeChannel> channel;
    if (window) limits.pad_input = window->pad_source();
    if (pad || runtime) {
        if (mode != LiveMode::launch) return 2;
        if (runtime) {
            channel = ps5::macos::map_runtime(STDIN_FILENO, false);
            if (!channel) return 2;
            ps5::macos::bind_runtime(limits, channel, ps5::gpu::Origin::live);
        } else limits.pad_input = ps5::macos::pad_source(STDIN_FILENO);
        if (!limits.pad_input) return 2;
    }
    if (execute) {
        // Offscreen samples retain correctness controls without running the
        // synthetic throughput benchmarks before a time-bounded capture.
        const bool sampling = launch.cpu.backend == ps5::runtime::Backend::native_blocks &&
                              realtime && !realtime_config.sample_directory.empty() &&
                              realtime_config.gameplay_directory.empty() &&
                              realtime_config.headless_audio && !window && !pad && !runtime;
        if (int status = prepare_cpu(launch.cpu, pad || runtime, sampling)) return status;
    }
    std::stop_source cancel;
    std::jthread monitor([&](std::stop_token done) {
        while (!done.stop_requested()) {
            if (interrupted || (window && window->closed) || (channel && channel->cancelled())) {
                cancel.request_stop();
                break;
            }
            std::this_thread::sleep_for(1ms);
        }
    });
    const unsigned budget = (mode == LiveMode::dt_init || mode == LiveMode::guest_main ||
                             mode == LiveMode::game_intent || mode == LiveMode::video_out ||
                             mode >= LiveMode::user_service) ? 65536 : 16;
    std::optional<bool> user_initiated;
    if (mode == LiveMode::launch) {
        // Advisory scheduling for the qualified execution thread only.
        (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
        user_initiated = qos_class_self() == QOS_CLASS_USER_INITIATED;
    }
    limits.preserve_join_time = execute && mode == LiveMode::launch;
    limits.max_dispatches = budget;
    // The live continuation can decode and verify an 8 MiB atlas during
    // startup. Keep a bounded slice while allowing the longer genuine upload.
    limits.timeout = realtime || progression ? 8s : 5s;
    limits.cancel = cancel.get_token();
    limits.record_draw_inputs = realtime || capture || progression;
    limits.dynamic_agc = dynamic_agc;
    limits.headless_audio = (headless_audio && progression) || realtime_config.headless_audio;
    limits.extended_cpu_after_submission = realtime ? realtime_config.extended_after : extended_after;
    if (progression) {
        const std::filesystem::path directory(argv[5]);
        if (mkdir(directory.c_str(), 0700) != 0) {
            std::cerr << "reason=progression_directory_create_failed\n";
            return 1;
        }
        auto progression_state = std::make_shared<ps5::runtime::live_profile::LiveProgression>(directory, step_input);
        if (step_input) limits.pad_input = [progression_state] { return progression_state->sample_pad(); };
        limits.record_submission_attempt = [progression_state](const auto& result) { progression_state->record(result); };
        limits.continue_submission = [progression_state](const auto& result, auto& engine, auto stop) {
            return progression_state->submit(result, engine, stop);
        };
    }
    if (realtime) {
        try {
            ps5::runtime::live_profile::bind_realtime(limits, realtime_config);
        } catch (const ps5::gpu::Error& error) {
            ps5::runtime::LiveReport blocked;
            blocked.result.reason = error.reason;
            blocked.result.graphics_error = error;
            print(blocked);
            return 1;
        } catch (const std::exception& error) {
            ps5::runtime::LiveReport blocked;
            blocked.result.reason = error.what();
            print(blocked);
            return 1;
        }
    }
    std::optional<ps5::runtime::live_profile::WindowAudio> audio;
    if (window && !limits.headless_audio) {
        audio.emplace(*window);
        if (audio->ready()) {
            limits.audio_sink = {
                .room = [&] { return audio->room(); },
                .submit = [&](std::span<const int16_t> pcm) { audio->submit(pcm); }};
        } else limits.headless_audio = true;
    }
    auto report = ps5::runtime::live(argv[1], mode, limits, selected);
    const char* file_status = "none";
    std::string receipt;
    if (capture && report.result.submission) {
        try {
            const auto bytes = ps5::gpu::encode_submission(*report.result.submission_for_file());
            ps5::gpu::save_capture(capture_file, bytes);
            file_status = "saved";
            receipt = registration_receipt(report.result, bytes);
        } catch (const std::runtime_error& error) {
            print(report, error.what(), user_initiated);
            return 1;
        }
    }
    print(report, file_status, user_initiated, receipt);
    if (window && window->closed && report.unchanged == true && report.result.reason == "cancelled")
        return 0;
    if (realtime)
        return std::cout && report.unchanged == true && report.result.reason == "live_frame_limit" &&
               (report.result.submissions_returned == realtime_config.frames ||
                (!realtime_config.gameplay_directory.empty() && report.result.submissions_returned)) ? 0 : 1;
    if (progression)
        return std::cout && report.unchanged == true && report.result.reason == "live_submission_stopped" ? 0 : 1;
    return std::cout && report.unchanged == true &&
           (execute ? report.verified : report.result.reason == "prepared") ? 0 : 1;
}

// Never let a capability probe fall through to the compatibility launcher.
// Until a runtime provider exists, no image, training files or cache are opened.
static int arm_cold_preflight(const char* source) {
    const auto now = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const auto selection = now();
    const auto* opt = std::getenv("PS5_EXPERIMENT_ARM_COLD");
    const auto* mode = std::getenv("PS5_ARM_COLD_CASE");
    const bool cold = mode && std::string_view(mode) == "cold";
    std::error_code ec;
    const auto status = std::filesystem::status(source, ec);
    if (!opt || std::string_view(opt) != "1" || !mode || (!cold && std::string_view(mode) != "warm") ||
        ec || !(std::filesystem::is_regular_file(status) || std::filesystem::is_directory(status))) {
        std::cerr << "reason=invalid_arm_preflight\n";
        return 2;
    }
    const bool linked = ps5::cpu::arm_program_present();
    const char* reason = linked ? "prelinked_program" :
                         cold ? "cold_compiler_unavailable" : "warm_loader_unavailable";
    const auto drain = now();
    std::cerr << R"(ARM_STARTUP {"status":"unsupported","reason":")" << reason
              << R"(","prelinked":)" << (linked ? "true" : "false")
              << R"(,"training_reads":0,"cache_reads":0,"selection_ns":)" << selection
              << R"(,"image_ready_ns":null,"drain_ns":)" << drain << R"(,"pending":0})" << '\n';
    return 1;
}

int main(int argc, char** argv) {
    ps5::runtime::live_profile::launch_timing.begin();
    if (argc >= 3 && std::string_view(argv[2]) == "--arm-cold-preflight")
        return argc == 3 ? arm_cold_preflight(argv[1]) : 2;
    const bool windowed = argc > 1 && std::string_view(argv[1]) == "--window";
    if (windowed) {
        std::move(argv + 2, argv + argc + 1, argv + 1);
        --argc;
    }
    if (windowed) {
        return ps5::runtime::live_profile::run_window([&](auto& window) {
            return launch_live(argc, argv, &window);
        });
    }
    return launch_live(argc, argv, nullptr);
}
