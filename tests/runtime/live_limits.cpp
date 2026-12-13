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
    for (auto mode : {LiveMode::prepare, LiveMode::prepare_atexit, LiveMode::first_call,
                      LiveMode::init_env, LiveMode::register_callbacks, LiveMode::prepare_init, LiveMode::dt_init,
                      LiveMode::prepare_main, LiveMode::guest_main,
                      LiveMode::prepare_intent, LiveMode::game_intent,
                      LiveMode::prepare_video, LiveMode::video_out,
                      LiveMode::prepare_user, LiveMode::user_service, LiveMode::prepare_pad, LiveMode::pad_init,
                      LiveMode::prepare_initial, LiveMode::initial_user, LiveMode::prepare_open, LiveMode::pad_open,
                      LiveMode::prepare_info, LiveMode::pad_info, LiveMode::prepare_copy, LiveMode::copy,
                      LiveMode::prepare_module, LiveMode::sysmodule, LiveMode::prepare_query, LiveMode::ngs2_query,
                      LiveMode::prepare_allocate, LiveMode::allocate, LiveMode::prepare_create, LiveMode::ngs2_create,
                      LiveMode::prepare_sampler, LiveMode::sampler_query, LiveMode::sampler_allocate, LiveMode::sampler_create,
                      LiveMode::prepare_mix, LiveMode::mix_copy, LiveMode::mix_query, LiveMode::mix_allocate, LiveMode::mix_create,
                      LiveMode::prepare_voices, LiveMode::rack_info, LiveMode::voice, LiveMode::control, LiveMode::voices,
                      LiveMode::prepare_reverb, LiveMode::reverb_query, LiveMode::reverb_allocate,
                      LiveMode::reverb_create, LiveMode::reverb_voice, LiveMode::prepare_run,
                      LiveMode::reverb_setup, LiveMode::parameter_copy, LiveMode::parameters, LiveMode::voice_run,
                      LiveMode::prepare_mastering, LiveMode::master_copy, LiveMode::master_query, LiveMode::master_alloc, LiveMode::master_create, LiveMode::prepare_routing, LiveMode::master_voices, LiveMode::first_route, LiveMode::first_play, LiveMode::routes, LiveMode::prepare_outputs, LiveMode::master_setup, LiveMode::output, LiveMode::output_play, LiveMode::outputs,
                      LiveMode::prepare_threads, LiveMode::attr_init, LiveMode::attr_stack, LiveMode::thread_create, LiveMode::attr_destroy, LiveMode::prepare_records, LiveMode::audio_zero, LiveMode::audio_copy, LiveMode::save_zero, LiveMode::save_name,
                      LiveMode::prepare_save_user, LiveMode::dialog_module, LiveMode::save_user, LiveMode::prepare_dialogs, LiveMode::save_data, LiveMode::common_dialog, LiveMode::save_dialog, LiveMode::mount_zero,
                      LiveMode::prepare_missing, LiveMode::save_mount, LiveMode::format, LiveMode::save_stat, LiveMode::save_unmount,
                      LiveMode::prepare_universal, LiveMode::uds_module, LiveMode::uds_zero, LiveMode::uds_initialize, LiveMode::uds_user, LiveMode::prepare_registration, LiveMode::uds_context, LiveMode::uds_handle, LiveMode::uds_register,
                      LiveMode::prepare_graphics, LiveMode::graphics_zero, LiveMode::graphics_reset, LiveMode::protect_write, LiveMode::protect_read,
                      LiveMode::prepare_agc, LiveMode::agc_init}) {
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
