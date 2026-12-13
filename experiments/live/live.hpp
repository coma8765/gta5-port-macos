#pragma once
#include "runtime/bounded.hpp"
#include <filesystem>

namespace ps5::runtime {
// The CLI qualifies the local backend before requesting execution.
struct LiveReport {
    Result result;
    std::optional<bool> unchanged;
    unsigned eager{}, relative{}, lazy{}, deferred{};
    bool verified{};
    unsigned verified_prefixes{}, prefix_dispatches{};
};
enum class LiveMode { prepare, prepare_atexit, first_call, init_env, register_callbacks, prepare_init, dt_init,
                      prepare_main, guest_main, prepare_intent, game_intent, prepare_video, video_out,
                      prepare_user, user_service, prepare_pad, pad_init,
                      prepare_initial, initial_user, prepare_open, pad_open,
                      prepare_info, pad_info, prepare_copy, copy,
                      prepare_module, sysmodule, prepare_query, ngs2_query,
                      prepare_allocate, allocate, prepare_create, ngs2_create,
                      prepare_sampler, sampler_query, sampler_allocate, sampler_create,
                      prepare_mix, mix_copy, mix_query, mix_allocate, mix_create,
                      prepare_voices, rack_info, voice, control, voices,
                      prepare_reverb, reverb_query, reverb_allocate, reverb_create, reverb_voice,
                      prepare_run, reverb_setup, parameter_copy, parameters, voice_run,
                      prepare_mastering, master_copy, master_query, master_alloc, master_create, prepare_routing, master_voices, first_route, first_play, routes, prepare_outputs, master_setup, output, output_play, outputs,
                      prepare_threads, attr_init, attr_stack, thread_create, attr_destroy, prepare_records, audio_zero, audio_copy, save_zero, save_name,
                      prepare_save_user, dialog_module, save_user, prepare_dialogs, save_data, common_dialog, save_dialog, mount_zero,
                      prepare_missing, save_mount, format, save_stat, save_unmount,
                      prepare_universal, uds_module, uds_zero, uds_initialize, uds_user, prepare_registration, uds_context, uds_handle, uds_register,
                      prepare_graphics, graphics_zero, graphics_reset, protect_write, protect_read,
                      prepare_agc, agc_init };
inline bool preparation_only(LiveMode mode) {
    return mode == LiveMode::prepare_agc ||
           mode == LiveMode::prepare_graphics ||
           mode == LiveMode::prepare_universal || mode == LiveMode::prepare_registration ||
           mode == LiveMode::prepare_missing ||
           mode == LiveMode::prepare_save_user || mode == LiveMode::prepare_dialogs ||
           mode == LiveMode::prepare_threads || mode == LiveMode::prepare_records ||
           mode == LiveMode::prepare_mastering || mode == LiveMode::prepare_routing || mode == LiveMode::prepare_outputs ||
           mode == LiveMode::prepare_run || mode == LiveMode::prepare_reverb || mode == LiveMode::prepare_voices || mode == LiveMode::prepare_mix || mode == LiveMode::prepare_sampler || mode == LiveMode::prepare_allocate || mode == LiveMode::prepare_create ||
           mode == LiveMode::prepare_module || mode == LiveMode::prepare_query ||
           mode == LiveMode::prepare_info || mode == LiveMode::prepare_copy ||
           mode == LiveMode::prepare_pad || mode == LiveMode::prepare_initial || mode == LiveMode::prepare_open ||
           mode == LiveMode::prepare_user || mode == LiveMode::prepare_video || mode == LiveMode::prepare_intent || mode == LiveMode::prepare_main ||
           mode == LiveMode::prepare_init || mode == LiveMode::prepare || mode == LiveMode::prepare_atexit;
}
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
