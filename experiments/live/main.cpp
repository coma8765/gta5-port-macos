#include "live.hpp"
#include "../gpu/diagnostics.hpp"
#include "../gpu/save.hpp"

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
    LiveMode mode;
    const bool capture = argc == 5 && std::string_view(argv[3]) == "--capture-submission";
    const std::string_view flag = (argc == 3 || capture) ? argv[2] : "";
    if (flag == "--prepare") mode = LiveMode::prepare;
    else if (flag == "--prepare-atexit") mode = LiveMode::prepare_atexit;
    else if (flag == "--prepare-dt-init") mode = LiveMode::prepare_init;
    else if (flag == "--execute-dt-init") mode = LiveMode::dt_init;
    else if (flag == "--prepare-main") mode = LiveMode::prepare_main;
    else if (flag == "--execute-main") mode = LiveMode::guest_main;
    else if (flag == "--prepare-game-intent") mode = LiveMode::prepare_intent;
    else if (flag == "--execute-game-intent") mode = LiveMode::game_intent;
    else if (flag == "--prepare-video-out") mode = LiveMode::prepare_video;
    else if (flag == "--execute-video-out") mode = LiveMode::video_out;
    else if (flag == "--prepare-pad-init") mode = LiveMode::prepare_pad;
    else if (flag == "--execute-pad-init") mode = LiveMode::pad_init;
    else if (flag == "--prepare-initial-user") mode = LiveMode::prepare_initial;
    else if (flag == "--execute-initial-user") mode = LiveMode::initial_user;
    else if (flag == "--prepare-pad-open") mode = LiveMode::prepare_open;
    else if (flag == "--execute-pad-open") mode = LiveMode::pad_open;
    else if (flag == "--prepare-pad-info") mode = LiveMode::prepare_info;
    else if (flag == "--execute-pad-info") mode = LiveMode::pad_info;
    else if (flag == "--prepare-copy") mode = LiveMode::prepare_copy;
    else if (flag == "--execute-copy") mode = LiveMode::copy;
    else if (flag == "--prepare-sysmodule") mode = LiveMode::prepare_module;
    else if (flag == "--execute-sysmodule") mode = LiveMode::sysmodule;
    else if (flag == "--prepare-ngs2-query") mode = LiveMode::prepare_query;
    else if (flag == "--execute-ngs2-query") mode = LiveMode::ngs2_query;
    else if (flag == "--prepare-user-service") mode = LiveMode::prepare_user;
    else if (flag == "--execute-user-service") mode = LiveMode::user_service;
    else if (flag == "--execute") mode = LiveMode::first_call;
    else if (flag == "--execute-init-env") mode = LiveMode::init_env;
    else if (flag == "--execute-atexit") mode = LiveMode::register_callbacks;
    else {
        std::cerr << "usage: ps5_live IMAGE (--prepare|--prepare-atexit|--execute|--execute-init-env|--execute-atexit|--prepare-dt-init|--execute-dt-init|--prepare-main|--execute-main|--prepare-game-intent|--execute-game-intent|--prepare-video-out|--execute-video-out|--prepare-user-service|--execute-user-service|--prepare-pad-init|--execute-pad-init|--prepare-initial-user|--execute-initial-user|--prepare-pad-open|--execute-pad-open|--prepare-pad-info|--execute-pad-info|--prepare-copy|--execute-copy|--prepare-sysmodule|--execute-sysmodule|--prepare-ngs2-query|--execute-ngs2-query)\n";
        return 2;
    }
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
