#include "live.hpp"
#include "../gpu/diagnostics.hpp"
#include "../gpu/save.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <iomanip>
#include <iostream>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unicorn/unicorn.h>

extern const char live_build_id[];

extern char** environ;
namespace {
volatile std::sig_atomic_t interrupted;
void interrupt(int) { interrupted = 1; }

// Keep qualification outside the guest deadline. Use this build's tests,
// never a cached pass file. Leave stdout exclusively for the local report.
bool qualify() {
    if (std::string_view(LIVE_CONFIG) != "Release" ||
        (uc_version(nullptr, nullptr) >> 8) != 0x020104) return false;
    std::string id = live_build_id, controls = LIVE_CONTROLS;
    std::string python = LIVE_PYTHON, script = LIVE_SCRIPT, build = LIVE_BUILD;
    char* args[] = {python.data(), script.data(), build.data(), id.data(), controls.data(), nullptr};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) return false;
    pid_t child{};
    bool started = !posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO) &&
        !posix_spawn(&child, python.c_str(), &actions, nullptr, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (!started) return false;
    int status{};
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR) return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

void print(const ps5::runtime::LiveReport& report, const char* file_status = "none") {
    const auto& r = report.result;
    auto number = [](std::optional<uint64_t> n) { return n ? std::to_string(*n) : "null"; };
    auto reason = r.reason;
    if (reason.empty() || reason.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:.#+/-") != reason.npos)
        reason = "runtime_error";
    std::cout << std::boolalpha
              << R"({"schema_version":1,"track":"live","executed":)" << r.executed
              << R"(,"init_env_returned":)" << r.init_env_returned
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
              << R"(,"play_events":)" << r.play_events
              << R"(,"main_services":)" << r.main_services
              << R"(,"verified":)" << report.verified
              << R"(,"last_stage":)" << std::quoted(r.stage)
              << R"(,"reason":)" << std::quoted(reason)
              << R"(,"module":)" << std::quoted(r.module)
              << R"(,"relative":)" << report.relative << R"(,"eager":)" << report.eager
              << R"(,"plt":)" << report.lazy << R"(,"deferred":)" << report.deferred
              << R"(,"dispatch_count":)" << r.dispatches
              << R"(,"elapsed_us":)" << r.elapsed_us
              << R"(,"source_unchanged":)" << (report.unchanged ? (*report.unchanged ? "true" : "false") : "null")
              << R"(,"guest_pc":)" << (r.executed ? std::to_string(r.exit.trap_pc ?
                  r.exit.trap_pc : r.exit.state.rip) : "null")
              << R"(,"resume_pc":)" << (r.target.empty() ? "null" : std::to_string(r.exit.state.rip))
              << R"(,"return_pc":)" << number(r.return_pc)
              << R"(,"target":)";
    if (r.target.empty()) std::cout << "null";
    else std::cout << std::quoted(r.target);
    const char* status = r.graphics_error ? "rejected" : r.submission ? "decoded" : "not_reached";
    std::cout << R"(,"graphics_submission":)" << std::quoted(status)
              << R"(,"capture_file":)" << std::quoted(file_status);
    if (r.submission) {
        const auto& capture = *r.submission;
        std::cout << R"(,"graphics_source":)" << std::quoted(
                      capture.origin == ps5::gpu::Origin::live ? "live" : "generated")
                  << R"(,"queue_id":)" << capture.queue_id
                  << R"(,"sequence":)" << capture.sequence
                  << R"(,"submit_pc":)" << capture.submit_pc
                  << R"(,"command_words":)" << capture.commands.words.size()
                  << R"(,"resource_count":)" << capture.resources.size();
    }
    if (r.graphics_error) {
        std::cout << R"(,"graphics_error":{"mode":"runtime")";
        ps5::gpu::diagnostic_fields(std::cout, *r.graphics_error);
        std::cout << "}";
    }
    std::cout << "}\n" << std::flush;
}
}

int main(int argc, char** argv) {
    using namespace std::literals;
    using ps5::runtime::LiveMode;
    const bool capture = argc == 5 && std::string_view(argv[3]) == "--capture-submission";
    const std::string_view flag = (argc == 3 || capture) ? argv[2] : "";
    struct Option { std::string_view flag; LiveMode mode; };
    constexpr Option options[] = {
        {"--prepare", LiveMode::prepare},
        {"--prepare-atexit", LiveMode::prepare_atexit},
        {"--prepare-dt-init", LiveMode::prepare_init},
        {"--execute-dt-init", LiveMode::dt_init},
        {"--prepare-main", LiveMode::prepare_main},
        {"--execute-main", LiveMode::guest_main},
        {"--prepare-game-intent", LiveMode::prepare_intent},
        {"--execute-game-intent", LiveMode::game_intent},
        {"--prepare-video-out", LiveMode::prepare_video},
        {"--execute-video-out", LiveMode::video_out},
        {"--prepare-pad-init", LiveMode::prepare_pad},
        {"--execute-pad-init", LiveMode::pad_init},
        {"--prepare-initial-user", LiveMode::prepare_initial},
        {"--execute-initial-user", LiveMode::initial_user},
        {"--prepare-pad-open", LiveMode::prepare_open},
        {"--execute-pad-open", LiveMode::pad_open},
        {"--prepare-pad-info", LiveMode::prepare_info},
        {"--execute-pad-info", LiveMode::pad_info},
        {"--prepare-copy", LiveMode::prepare_copy},
        {"--execute-copy", LiveMode::copy},
        {"--prepare-sysmodule", LiveMode::prepare_module},
        {"--execute-sysmodule", LiveMode::sysmodule},
        {"--prepare-ngs2-query", LiveMode::prepare_query},
        {"--execute-ngs2-query", LiveMode::ngs2_query},
        {"--prepare-user-service", LiveMode::prepare_user},
        {"--execute-user-service", LiveMode::user_service},
        {"--execute", LiveMode::first_call},
        {"--execute-init-env", LiveMode::init_env},
        {"--execute-atexit", LiveMode::register_callbacks},
        {"--prepare-allocate", LiveMode::prepare_allocate},
        {"--execute-allocate", LiveMode::allocate},
        {"--prepare-ngs2-create", LiveMode::prepare_create},
        {"--execute-ngs2-create", LiveMode::ngs2_create},
        {"--prepare-sampler", LiveMode::prepare_sampler},
        {"--execute-sampler-query", LiveMode::sampler_query},
        {"--execute-sampler-allocate", LiveMode::sampler_allocate},
        {"--execute-sampler", LiveMode::sampler_create},
        {"--prepare-submixer", LiveMode::prepare_mix},
        {"--execute-submixer-copy", LiveMode::mix_copy},
        {"--execute-submixer-query", LiveMode::mix_query},
        {"--execute-submixer-allocate", LiveMode::mix_allocate},
        {"--execute-submixer", LiveMode::mix_create},
        {"--prepare-voices", LiveMode::prepare_voices},
        {"--execute-rack-info", LiveMode::rack_info},
        {"--execute-voice", LiveMode::voice},
        {"--execute-voice-control", LiveMode::control},
        {"--execute-voices", LiveMode::voices},
        {"--prepare-reverb", LiveMode::prepare_reverb},
        {"--execute-reverb-query", LiveMode::reverb_query},
        {"--execute-reverb-allocate", LiveMode::reverb_allocate},
        {"--execute-reverb-create", LiveMode::reverb_create},
        {"--execute-reverb", LiveMode::reverb_voice},
        {"--prepare-voice-run", LiveMode::prepare_run},
        {"--execute-reverb-setup", LiveMode::reverb_setup},
        {"--execute-parameter-copy", LiveMode::parameter_copy},
        {"--execute-parameters", LiveMode::parameters},
        {"--execute-voice-run", LiveMode::voice_run},
        {"--prepare-mastering", LiveMode::prepare_mastering},
        {"--execute-master-copy", LiveMode::master_copy},
        {"--execute-master-query", LiveMode::master_query},
        {"--execute-master-alloc", LiveMode::master_alloc},
        {"--execute-mastering", LiveMode::master_create},
        {"--prepare-routing", LiveMode::prepare_routing},
        {"--execute-master-voices", LiveMode::master_voices},
        {"--execute-first-route", LiveMode::first_route},
        {"--execute-first-play", LiveMode::first_play},
        {"--execute-routing", LiveMode::routes},
        {"--prepare-outputs", LiveMode::prepare_outputs},
        {"--execute-master-setup", LiveMode::master_setup},
        {"--execute-output", LiveMode::output},
        {"--execute-output-play", LiveMode::output_play},
        {"--execute-outputs", LiveMode::outputs},
        {"--prepare-threads", LiveMode::prepare_threads},
        {"--execute-attr-init", LiveMode::attr_init},
        {"--execute-attr-stack", LiveMode::attr_stack},
        {"--execute-thread-create", LiveMode::thread_create},
        {"--execute-threads", LiveMode::attr_destroy},
        {"--prepare-records", LiveMode::prepare_records},
        {"--execute-audio-zero", LiveMode::audio_zero},
        {"--execute-audio-copy", LiveMode::audio_copy},
        {"--execute-save-zero", LiveMode::save_zero},
        {"--execute-records", LiveMode::save_name},
        {"--prepare-save-user", LiveMode::prepare_save_user},
        {"--execute-dialog-module", LiveMode::dialog_module},
        {"--execute-save-user", LiveMode::save_user},
        {"--prepare-dialogs", LiveMode::prepare_dialogs},
        {"--execute-save-data", LiveMode::save_data},
        {"--execute-common-dialog", LiveMode::common_dialog},
        {"--execute-save-dialog", LiveMode::save_dialog},
        {"--execute-dialogs", LiveMode::mount_zero},
        {"--prepare-missing", LiveMode::prepare_missing},
        {"--execute-save-mount", LiveMode::save_mount},
        {"--execute-format", LiveMode::format},
        {"--execute-save-stat", LiveMode::save_stat},
        {"--execute-missing", LiveMode::save_unmount},
        {"--prepare-universal", LiveMode::prepare_universal},
        {"--execute-uds-module", LiveMode::uds_module},
        {"--execute-uds-zero", LiveMode::uds_zero},
        {"--execute-uds-initialize", LiveMode::uds_initialize},
        {"--execute-universal", LiveMode::uds_user},
        {"--prepare-registration", LiveMode::prepare_registration},
        {"--execute-uds-context", LiveMode::uds_context},
        {"--execute-uds-handle", LiveMode::uds_handle},
        {"--execute-registration", LiveMode::uds_register},
        {"--prepare-graphics", LiveMode::prepare_graphics},
        {"--execute-graphics-zero", LiveMode::graphics_zero},
        {"--execute-graphics-reset", LiveMode::graphics_reset},
        {"--execute-protect-write", LiveMode::protect_write},
        {"--execute-graphics", LiveMode::protect_read},
        {"--prepare-agc", LiveMode::prepare_agc},
        {"--execute-agc", LiveMode::agc_init},
    };
    const auto option = std::ranges::find(options, flag, &Option::flag);
    if (option == std::end(options)) {
        std::cerr << "usage: ps5_live IMAGE MODE [--capture-submission NEW_FILE]\nAvailable modes\n";
        for (const auto& item : options) std::cerr << "  " << item.flag << '\n';
        return 2;
    }
    const auto mode = option->mode;
    bool execute = !preparation_only(mode);
    if (capture && !execute) return 2;
    std::signal(SIGINT, interrupt);
    if (execute && (!qualify() || interrupted)) {
        ps5::runtime::LiveReport blocked;
        blocked.result.reason = interrupted ? "cancelled" : "backend_unqualified";
        print(blocked);
        return 1;
    }
    std::stop_source cancel;
    std::jthread monitor([&](std::stop_token done) {
        while (!done.stop_requested() && !interrupted) std::this_thread::sleep_for(1ms);
        if (interrupted) cancel.request_stop();
    });
    const unsigned budget = (mode == LiveMode::dt_init || mode == LiveMode::guest_main ||
                             mode == LiveMode::game_intent || mode == LiveMode::video_out ||
                             mode >= LiveMode::user_service) ? 65536 : 16;
    auto report = ps5::runtime::live(argv[1], mode, {budget, 5s, cancel.get_token()});
    const char* file_status = "none";
    if (capture && report.result.submission) {
        try {
            ps5::gpu::save_capture(argv[4], ps5::gpu::encode_submission(*report.result.submission));
            file_status = "saved";
        } catch (const std::runtime_error& error) {
            print(report, error.what());
            return 1;
        }
    }
    print(report, file_status);
    return std::cout && report.unchanged == true &&
           (execute ? report.verified : report.result.reason == "prepared") ? 0 : 1;
}
