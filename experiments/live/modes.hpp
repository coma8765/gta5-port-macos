#pragma once
#include <array>
#include <cstddef>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime {
namespace live_profile {
enum class Through { first_call, callbacks, constructors, game_intent, video_out, user_service, pad_init, initial_user, pad_open, pad_info, copy, sysmodule, ngs2_query, allocate, ngs2_create,
                     sampler_query, sampler_allocate, sampler_create,
                     mix_copy, mix_query, mix_allocate, mix_create, rack_info, voice, control, voices,
                     reverb_query, reverb_allocate, reverb_create, reverb_voice,
                     reverb_setup, parameter_copy, parameters, voice_run,
                     master_copy, master_query, master_alloc, master_create, master_voices, first_route, first_play, routes, master_setup, output, output_play, outputs,
                     attr_init, attr_stack, thread_create, attr_destroy, audio_zero, audio_copy, save_zero, save_name,
                     dialog_module, save_user, save_data, common_dialog, save_dialog, mount_zero,
                     save_mount, format, save_stat, save_unmount,
                     uds_module, uds_zero, uds_initialize, uds_user, uds_context, uds_handle, uds_register,
                     graphics_zero, graphics_reset, protect_write, protect_read,
                     agc_init,
                     agc_defaults, agc_internal, agc_trinity,
                     registration_query,
                     direct_allocate, direct_label, direct_map,
                     first_clear, first_copy, second_clear, second_copy,
                     default_owner,
                     max_name_length,
                     sync_allocate, sync_label, sync_map,
                     sync_owner, sync_limit,
                     layout_clear, layout_reset,
                     surface_size, surface_allocate,
                     surface_label, surface_map,
                     surface_registration, second_surface,
                     video_attribute, video_entries,
                     video_buffers,
                     stream_allocate, stream_label,
                     stream_map, stream_clear,
                     stream_records, stream_views,
                     static_map, static_copy,
                     resource_entry,
                     first_name, sections,
                     shader_header, shader_code,
                     shader,
                     shader_owner, shader_inputs,
                     input_map, graphics_callbacks,
                     callback_table,
                     counter_frequency,
                     system_status, resource_fill,
                     first_lookup, resource_lookups,
                     resource_allocation,
                     bulk_copy,
                     resource_tables,
                     callback_allocation,
                     application_storage,
                     operator_new,
                     thread_pad_construct,
                     thread_pad_launch,
                     thread_pad_release,
                     thread_pad_destroy,
                     worker_group,
                     resource_reader,
                     reader_free,
                     image_header,
                     image_data,
                     image_workspace,
                     image_inflate,
                     image_pixels,
                     image_release,
                     texture_layout,
                     texture_map,
                     texture_upload, launch };
}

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
                      prepare_agc, agc_init,
                      prepare_defaults, agc_defaults, agc_internal, agc_trinity,
                      prepare_driver, registration_query,
                      prepare_direct, direct_allocate, direct_label, direct_map,
                      prepare_buffers, first_clear, first_copy, second_clear, second_copy,
                      prepare_owner, default_owner,
                      prepare_name_limit, max_name_length,
                      prepare_sync_buffer, sync_allocate, sync_label, sync_map,
                      prepare_sync_registration, sync_owner, sync_limit,
                      prepare_surface_layout, layout_clear, layout_reset,
                      prepare_surface_allocate, surface_size, surface_allocate,
                      prepare_surface_map, surface_label, surface_map,
                      prepare_display_buffers, surface_registration, second_surface,
                      prepare_display_attributes, video_attribute, video_entries,
                      prepare_register_buffers, video_buffers,
                      prepare_stream_label, stream_allocate, stream_label,
                      prepare_stream_map, stream_map, stream_clear,
                      prepare_stream_views, stream_records, stream_views,
                      prepare_static_data, static_map, static_copy,
                      prepare_resource_entry, resource_entry,
                      prepare_sections, first_name, sections,
                      prepare_shader_input, shader_header, shader_code,
                      prepare_create_shader, shader,
                      prepare_shader_inputs, shader_owner, shader_inputs,
                      prepare_graphics_callbacks, input_map, graphics_callbacks,
                      prepare_callback_table, callback_table,
                      prepare_frequency, counter_frequency,
                      prepare_resource_fill, system_status, resource_fill,
                      prepare_resource_lookups, first_lookup, resource_lookups,
                      prepare_resource_allocation, resource_allocation,
                      prepare_bulk_copy, bulk_copy,
                      prepare_resource_tables, resource_tables,
                      prepare_callback_allocation, callback_allocation,
                      prepare_application_storage, application_storage,
                      prepare_operator_new, operator_new,
                      prepare_thread_pad, thread_pad_construct,
                      prepare_worker_start, thread_pad_launch,
                      prepare_worker_release, thread_pad_release,
                      prepare_worker_parent, thread_pad_destroy,
                      prepare_worker_group, worker_group,
                      prepare_resource_reader, resource_reader,
                      prepare_reader_free, reader_free,
                      prepare_image_header, image_header,
                      prepare_image_data, image_data,
                      prepare_image_workspace, image_workspace,
                      prepare_image_inflate, image_inflate,
                      prepare_image_pixels, image_pixels,
                      prepare_image_release, image_release,
                      prepare_texture_layout, texture_layout,
                      prepare_texture_map, texture_map,
                      prepare_texture_upload, texture_upload,
                      prepare_launch, launch, count };

// A CLI flag selects one link profile. Grouped executions include the
// preceding N commands in the same group, each in a fresh session.
struct LiveOption {
    std::string_view flag;
    LiveMode mode;
    live_profile::Through through;
    unsigned prefixes{};
    constexpr bool prepares() const { return flag.starts_with("--prepare"); }
};

namespace live_profile {
inline constexpr LiveOption options[] = {
    {"--prepare", LiveMode::prepare, Through::first_call},

    {"--prepare-atexit", LiveMode::prepare_atexit, Through::callbacks},
    {"--execute", LiveMode::first_call, Through::first_call},
    {"--execute-init-env", LiveMode::init_env, Through::first_call},
    {"--execute-atexit", LiveMode::register_callbacks, Through::callbacks},

    {"--prepare-dt-init", LiveMode::prepare_init, Through::constructors},
    {"--execute-dt-init", LiveMode::dt_init, Through::constructors},

    {"--prepare-main", LiveMode::prepare_main, Through::constructors},
    {"--execute-main", LiveMode::guest_main, Through::constructors},

    {"--prepare-game-intent", LiveMode::prepare_intent, Through::game_intent},
    {"--execute-game-intent", LiveMode::game_intent, Through::game_intent},

    {"--prepare-video-out", LiveMode::prepare_video, Through::video_out},
    {"--execute-video-out", LiveMode::video_out, Through::video_out},

    {"--prepare-user-service", LiveMode::prepare_user, Through::user_service},
    {"--execute-user-service", LiveMode::user_service, Through::user_service},

    {"--prepare-pad-init", LiveMode::prepare_pad, Through::pad_init},
    {"--execute-pad-init", LiveMode::pad_init, Through::pad_init},

    {"--prepare-initial-user", LiveMode::prepare_initial, Through::initial_user},
    {"--execute-initial-user", LiveMode::initial_user, Through::initial_user},

    {"--prepare-pad-open", LiveMode::prepare_open, Through::pad_open},
    {"--execute-pad-open", LiveMode::pad_open, Through::pad_open},

    {"--prepare-pad-info", LiveMode::prepare_info, Through::pad_info},
    {"--execute-pad-info", LiveMode::pad_info, Through::pad_info},

    {"--prepare-copy", LiveMode::prepare_copy, Through::copy},
    {"--execute-copy", LiveMode::copy, Through::copy},

    {"--prepare-sysmodule", LiveMode::prepare_module, Through::sysmodule},
    {"--execute-sysmodule", LiveMode::sysmodule, Through::sysmodule},

    {"--prepare-ngs2-query", LiveMode::prepare_query, Through::ngs2_query},
    {"--execute-ngs2-query", LiveMode::ngs2_query, Through::ngs2_query},

    {"--prepare-allocate", LiveMode::prepare_allocate, Through::allocate},
    {"--execute-allocate", LiveMode::allocate, Through::allocate},

    {"--prepare-ngs2-create", LiveMode::prepare_create, Through::ngs2_create},
    {"--execute-ngs2-create", LiveMode::ngs2_create, Through::ngs2_create},

    {"--prepare-sampler", LiveMode::prepare_sampler, Through::sampler_create},
    {"--execute-sampler-query", LiveMode::sampler_query, Through::sampler_query},
    {"--execute-sampler-allocate", LiveMode::sampler_allocate, Through::sampler_allocate, 1},
    {"--execute-sampler", LiveMode::sampler_create, Through::sampler_create, 2},

    {"--prepare-submixer", LiveMode::prepare_mix, Through::mix_create},
    {"--execute-submixer-copy", LiveMode::mix_copy, Through::mix_copy},
    {"--execute-submixer-query", LiveMode::mix_query, Through::mix_query, 1},
    {"--execute-submixer-allocate", LiveMode::mix_allocate, Through::mix_allocate, 2},
    {"--execute-submixer", LiveMode::mix_create, Through::mix_create, 3},

    {"--prepare-voices", LiveMode::prepare_voices, Through::voices},
    {"--execute-rack-info", LiveMode::rack_info, Through::rack_info},
    {"--execute-voice", LiveMode::voice, Through::voice, 1},
    {"--execute-voice-control", LiveMode::control, Through::control, 2},
    {"--execute-voices", LiveMode::voices, Through::voices, 3},

    {"--prepare-reverb", LiveMode::prepare_reverb, Through::reverb_voice},
    {"--execute-reverb-query", LiveMode::reverb_query, Through::reverb_query},
    {"--execute-reverb-allocate", LiveMode::reverb_allocate, Through::reverb_allocate, 1},
    {"--execute-reverb-create", LiveMode::reverb_create, Through::reverb_create, 2},
    {"--execute-reverb", LiveMode::reverb_voice, Through::reverb_voice, 3},

    {"--prepare-voice-run", LiveMode::prepare_run, Through::voice_run},
    {"--execute-reverb-setup", LiveMode::reverb_setup, Through::reverb_setup},
    {"--execute-parameter-copy", LiveMode::parameter_copy, Through::parameter_copy, 1},
    {"--execute-parameters", LiveMode::parameters, Through::parameters, 2},
    {"--execute-voice-run", LiveMode::voice_run, Through::voice_run, 3},

    {"--prepare-mastering", LiveMode::prepare_mastering, Through::master_create},
    {"--execute-master-copy", LiveMode::master_copy, Through::master_copy},
    {"--execute-master-query", LiveMode::master_query, Through::master_query, 1},
    {"--execute-master-alloc", LiveMode::master_alloc, Through::master_alloc, 2},
    {"--execute-mastering", LiveMode::master_create, Through::master_create, 3},

    {"--prepare-routing", LiveMode::prepare_routing, Through::routes},
    {"--execute-master-voices", LiveMode::master_voices, Through::master_voices},
    {"--execute-first-route", LiveMode::first_route, Through::first_route, 1},
    {"--execute-first-play", LiveMode::first_play, Through::first_play, 2},
    {"--execute-routing", LiveMode::routes, Through::routes, 3},

    {"--prepare-outputs", LiveMode::prepare_outputs, Through::outputs},
    {"--execute-master-setup", LiveMode::master_setup, Through::master_setup},
    {"--execute-output", LiveMode::output, Through::output, 1},
    {"--execute-output-play", LiveMode::output_play, Through::output_play, 2},
    {"--execute-outputs", LiveMode::outputs, Through::outputs, 3},

    {"--prepare-threads", LiveMode::prepare_threads, Through::attr_destroy},
    {"--execute-attr-init", LiveMode::attr_init, Through::attr_init},
    {"--execute-attr-stack", LiveMode::attr_stack, Through::attr_stack, 1},
    {"--execute-thread-create", LiveMode::thread_create, Through::thread_create, 2},
    {"--execute-threads", LiveMode::attr_destroy, Through::attr_destroy, 3},

    {"--prepare-records", LiveMode::prepare_records, Through::save_name},
    {"--execute-audio-zero", LiveMode::audio_zero, Through::audio_zero},
    {"--execute-audio-copy", LiveMode::audio_copy, Through::audio_copy, 1},
    {"--execute-save-zero", LiveMode::save_zero, Through::save_zero, 2},
    {"--execute-records", LiveMode::save_name, Through::save_name, 3},

    {"--prepare-save-user", LiveMode::prepare_save_user, Through::save_user},
    {"--execute-dialog-module", LiveMode::dialog_module, Through::dialog_module},
    {"--execute-save-user", LiveMode::save_user, Through::save_user, 1},

    {"--prepare-dialogs", LiveMode::prepare_dialogs, Through::mount_zero},
    {"--execute-save-data", LiveMode::save_data, Through::save_data},
    {"--execute-common-dialog", LiveMode::common_dialog, Through::common_dialog, 1},
    {"--execute-save-dialog", LiveMode::save_dialog, Through::save_dialog, 2},
    {"--execute-dialogs", LiveMode::mount_zero, Through::mount_zero, 3},

    {"--prepare-missing", LiveMode::prepare_missing, Through::save_unmount},
    {"--execute-save-mount", LiveMode::save_mount, Through::save_mount},
    {"--execute-format", LiveMode::format, Through::format, 1},
    {"--execute-save-stat", LiveMode::save_stat, Through::save_stat, 2},
    {"--execute-missing", LiveMode::save_unmount, Through::save_unmount, 3},

    {"--prepare-universal", LiveMode::prepare_universal, Through::uds_user},
    {"--execute-uds-module", LiveMode::uds_module, Through::uds_module},
    {"--execute-uds-zero", LiveMode::uds_zero, Through::uds_zero, 1},
    {"--execute-uds-initialize", LiveMode::uds_initialize, Through::uds_initialize, 2},
    {"--execute-universal", LiveMode::uds_user, Through::uds_user, 3},

    {"--prepare-registration", LiveMode::prepare_registration, Through::uds_register},
    {"--execute-uds-context", LiveMode::uds_context, Through::uds_context},
    {"--execute-uds-handle", LiveMode::uds_handle, Through::uds_handle, 1},
    {"--execute-registration", LiveMode::uds_register, Through::uds_register, 2},

    {"--prepare-graphics", LiveMode::prepare_graphics, Through::protect_read},
    {"--execute-graphics-zero", LiveMode::graphics_zero, Through::graphics_zero},
    {"--execute-graphics-reset", LiveMode::graphics_reset, Through::graphics_reset, 1},
    {"--execute-protect-write", LiveMode::protect_write, Through::protect_write, 2},
    {"--execute-graphics", LiveMode::protect_read, Through::protect_read, 3},

    {"--prepare-agc", LiveMode::prepare_agc, Through::agc_init},
    {"--execute-agc", LiveMode::agc_init, Through::agc_init},

    {"--prepare-defaults", LiveMode::prepare_defaults, Through::agc_trinity},
    {"--execute-agc-defaults", LiveMode::agc_defaults, Through::agc_defaults},
    {"--execute-agc-internal", LiveMode::agc_internal, Through::agc_internal},
    {"--execute-defaults", LiveMode::agc_trinity, Through::agc_trinity, 1},

    {"--prepare-driver", LiveMode::prepare_driver, Through::registration_query},
    {"--execute-driver", LiveMode::registration_query, Through::registration_query},

    {"--prepare-direct", LiveMode::prepare_direct, Through::direct_map},
    {"--execute-direct-allocate", LiveMode::direct_allocate, Through::direct_allocate},
    {"--execute-direct-label", LiveMode::direct_label, Through::direct_label},
    {"--execute-direct", LiveMode::direct_map, Through::direct_map, 1},

    {"--prepare-buffers", LiveMode::prepare_buffers, Through::second_copy},
    {"--execute-first-clear", LiveMode::first_clear, Through::first_clear},
    {"--execute-first-copy", LiveMode::first_copy, Through::first_copy, 1},
    {"--execute-second-clear", LiveMode::second_clear, Through::second_clear},
    {"--execute-buffers", LiveMode::second_copy, Through::second_copy, 1},

    {"--prepare-owner", LiveMode::prepare_owner, Through::default_owner},
    {"--execute-owner", LiveMode::default_owner, Through::default_owner},

    {"--prepare-name-limit", LiveMode::prepare_name_limit, Through::max_name_length},
    {"--execute-name-limit", LiveMode::max_name_length, Through::max_name_length},

    {"--prepare-sync-buffer", LiveMode::prepare_sync_buffer, Through::sync_map},
    {"--execute-sync-allocate", LiveMode::sync_allocate, Through::sync_allocate},
    {"--execute-sync-label", LiveMode::sync_label, Through::sync_label, 1},
    {"--execute-sync-buffer", LiveMode::sync_map, Through::sync_map},

    {"--prepare-sync-registration", LiveMode::prepare_sync_registration, Through::sync_limit},
    {"--execute-sync-owner", LiveMode::sync_owner, Through::sync_owner},
    {"--execute-sync-registration", LiveMode::sync_limit, Through::sync_limit, 1},

    {"--prepare-surface-layout", LiveMode::prepare_surface_layout, Through::layout_reset},
    {"--execute-layout-clear", LiveMode::layout_clear, Through::layout_clear},
    {"--execute-surface-layout", LiveMode::layout_reset, Through::layout_reset, 1},

    {"--prepare-surface-allocate", LiveMode::prepare_surface_allocate, Through::surface_allocate},
    {"--execute-surface-size", LiveMode::surface_size, Through::surface_size},
    {"--execute-surface-allocate", LiveMode::surface_allocate, Through::surface_allocate, 1},

    {"--prepare-surface-map", LiveMode::prepare_surface_map, Through::surface_map},
    {"--execute-surface-label", LiveMode::surface_label, Through::surface_label},
    {"--execute-surface-map", LiveMode::surface_map, Through::surface_map, 1},

    {"--prepare-display-buffers", LiveMode::prepare_display_buffers, Through::second_surface},
    {"--execute-surface-registration", LiveMode::surface_registration, Through::surface_registration},
    {"--execute-display-buffers", LiveMode::second_surface, Through::second_surface, 1},

    {"--prepare-display-attributes", LiveMode::prepare_display_attributes, Through::video_entries},
    {"--execute-video-attribute", LiveMode::video_attribute, Through::video_attribute},
    {"--execute-display-attributes", LiveMode::video_entries, Through::video_entries, 1},

    {"--prepare-register-buffers", LiveMode::prepare_register_buffers, Through::video_buffers},
    {"--execute-register-buffers", LiveMode::video_buffers, Through::video_buffers},

    {"--prepare-stream-label", LiveMode::prepare_stream_label, Through::stream_label},
    {"--execute-stream-allocate", LiveMode::stream_allocate, Through::stream_allocate},
    {"--execute-stream-label", LiveMode::stream_label, Through::stream_label, 1},

    {"--prepare-stream-map", LiveMode::prepare_stream_map, Through::stream_clear},
    {"--execute-stream-mapping", LiveMode::stream_map, Through::stream_map},
    {"--execute-stream-map", LiveMode::stream_clear, Through::stream_clear, 1},

    {"--prepare-stream-views", LiveMode::prepare_stream_views, Through::stream_views},
    {"--execute-stream-records", LiveMode::stream_records, Through::stream_records},
    {"--execute-stream-views", LiveMode::stream_views, Through::stream_views, 1},

    {"--prepare-static-data", LiveMode::prepare_static_data, Through::static_copy},
    {"--execute-static-map", LiveMode::static_map, Through::static_map},
    {"--execute-static-data", LiveMode::static_copy, Through::static_copy, 1},

    {"--prepare-resource-entry", LiveMode::prepare_resource_entry, Through::resource_entry},
    {"--execute-resource-entry", LiveMode::resource_entry, Through::resource_entry},

    {"--prepare-sections", LiveMode::prepare_sections, Through::sections},
    {"--execute-first-name", LiveMode::first_name, Through::first_name},
    {"--execute-sections", LiveMode::sections, Through::sections, 1},

    {"--prepare-shader-input", LiveMode::prepare_shader_input, Through::shader_code},
    {"--execute-shader-header", LiveMode::shader_header, Through::shader_header},
    {"--execute-shader-input", LiveMode::shader_code, Through::shader_code, 1},

    {"--prepare-create-shader", LiveMode::prepare_create_shader, Through::shader},
    {"--execute-create-shader", LiveMode::shader, Through::shader},

    {"--prepare-shader-inputs", LiveMode::prepare_shader_inputs, Through::shader_inputs},
    {"--execute-shader-owner", LiveMode::shader_owner, Through::shader_owner},
    {"--execute-shader-inputs", LiveMode::shader_inputs, Through::shader_inputs, 1},

    {"--prepare-graphics-callbacks", LiveMode::prepare_graphics_callbacks, Through::graphics_callbacks},
    {"--execute-input-map", LiveMode::input_map, Through::input_map},
    {"--execute-graphics-callbacks", LiveMode::graphics_callbacks, Through::graphics_callbacks, 1},

    {"--prepare-callback-table", LiveMode::prepare_callback_table, Through::callback_table},
    {"--execute-callback-table", LiveMode::callback_table, Through::callback_table},

    {"--prepare-frequency", LiveMode::prepare_frequency, Through::counter_frequency},
    {"--execute-frequency", LiveMode::counter_frequency, Through::counter_frequency},

    {"--prepare-resource-fill", LiveMode::prepare_resource_fill, Through::resource_fill},
    {"--execute-system-status", LiveMode::system_status, Through::system_status},
    {"--execute-resource-fill", LiveMode::resource_fill, Through::resource_fill, 1},

    {"--prepare-resource-lookups", LiveMode::prepare_resource_lookups, Through::resource_lookups},
    {"--execute-first-lookup", LiveMode::first_lookup, Through::first_lookup},
    {"--execute-resource-lookups", LiveMode::resource_lookups, Through::resource_lookups, 1},

    {"--prepare-resource-allocation", LiveMode::prepare_resource_allocation, Through::resource_allocation},
    {"--execute-resource-allocation", LiveMode::resource_allocation, Through::resource_allocation},

    {"--prepare-bulk-copy", LiveMode::prepare_bulk_copy, Through::bulk_copy},
    {"--execute-bulk-copy", LiveMode::bulk_copy, Through::bulk_copy},

    {"--prepare-resource-tables", LiveMode::prepare_resource_tables, Through::resource_tables},
    {"--execute-resource-tables", LiveMode::resource_tables, Through::resource_tables},

    {"--prepare-callback-allocation", LiveMode::prepare_callback_allocation, Through::callback_allocation},
    {"--execute-callback-allocation", LiveMode::callback_allocation, Through::callback_allocation},

    {"--prepare-application-storage", LiveMode::prepare_application_storage, Through::application_storage},
    {"--execute-application-storage", LiveMode::application_storage, Through::application_storage},

    {"--prepare-operator-new", LiveMode::prepare_operator_new, Through::operator_new},
    {"--execute-operator-new", LiveMode::operator_new, Through::operator_new},

    {"--prepare-thread-pad", LiveMode::prepare_thread_pad, Through::thread_pad_construct},
    {"--execute-thread-pad", LiveMode::thread_pad_construct, Through::thread_pad_construct},

    {"--prepare-worker-start", LiveMode::prepare_worker_start, Through::thread_pad_launch},
    {"--execute-worker-start", LiveMode::thread_pad_launch, Through::thread_pad_launch},

    {"--prepare-worker-release", LiveMode::prepare_worker_release, Through::thread_pad_release},
    {"--execute-worker-release", LiveMode::thread_pad_release, Through::thread_pad_release},

    {"--prepare-worker-parent", LiveMode::prepare_worker_parent, Through::thread_pad_destroy},
    {"--execute-worker-parent", LiveMode::thread_pad_destroy, Through::thread_pad_destroy},

    {"--prepare-worker-group", LiveMode::prepare_worker_group, Through::worker_group},
    {"--execute-worker-group", LiveMode::worker_group, Through::worker_group},

    {"--prepare-resource-reader", LiveMode::prepare_resource_reader, Through::resource_reader},
    {"--execute-resource-reader", LiveMode::resource_reader, Through::resource_reader},

    {"--prepare-reader-free", LiveMode::prepare_reader_free, Through::reader_free},
    {"--execute-reader-free", LiveMode::reader_free, Through::reader_free},

    {"--prepare-image-header", LiveMode::prepare_image_header, Through::image_header},
    {"--execute-image-header", LiveMode::image_header, Through::image_header},

    {"--prepare-image-data", LiveMode::prepare_image_data, Through::image_data},
    {"--execute-image-data", LiveMode::image_data, Through::image_data},

    {"--prepare-image-workspace", LiveMode::prepare_image_workspace, Through::image_workspace},
    {"--execute-image-workspace", LiveMode::image_workspace, Through::image_workspace},

    {"--prepare-image-inflate", LiveMode::prepare_image_inflate, Through::image_inflate},
    {"--execute-image-inflate", LiveMode::image_inflate, Through::image_inflate},

    {"--prepare-image-pixels", LiveMode::prepare_image_pixels, Through::image_pixels},
    {"--execute-image-pixels", LiveMode::image_pixels, Through::image_pixels},

    {"--prepare-image-release", LiveMode::prepare_image_release, Through::image_release},
    {"--execute-image-release", LiveMode::image_release, Through::image_release},

    {"--prepare-texture-layout", LiveMode::prepare_texture_layout, Through::texture_layout},
    {"--execute-texture-layout", LiveMode::texture_layout, Through::texture_layout},

    {"--prepare-texture-map", LiveMode::prepare_texture_map, Through::texture_map},
    {"--execute-texture-map", LiveMode::texture_map, Through::texture_map},

    {"--prepare-texture-upload", LiveMode::prepare_texture_upload, Through::texture_upload},
    {"--execute-texture-upload", LiveMode::texture_upload, Through::texture_upload},

    {"--prepare-launch", LiveMode::prepare_launch, Through::launch},
    {"--execute-launch", LiveMode::launch, Through::launch},
};

static_assert([] {
    if (std::size(options) != static_cast<size_t>(LiveMode::count)) return false;
    for (size_t i = 0; i < std::size(options); ++i) {
        const auto& entry = options[i];
        if (static_cast<size_t>(entry.mode) != i || entry.prefixes > 3 ||
            (!entry.prepares() && !entry.flag.starts_with("--execute"))) return false;
        if (entry.prefixes && (!i || entry.prepares() || options[i - 1].prepares() ||
                               options[i - 1].prefixes + 1 != entry.prefixes)) return false;
        for (size_t j = 0; j < i; ++j)
            if (options[j].flag == entry.flag) return false;
    }
    return true;
}());

inline constexpr auto ordered_modes = [] {
    std::array<LiveMode, std::size(options)> modes{};
    for (size_t i = 0; i < modes.size(); ++i) modes[i] = options[i].mode;
    return modes;
}();
}
inline constexpr const LiveOption& live_option(LiveMode mode) {
    if (static_cast<size_t>(mode) >= std::size(live_profile::options)) throw std::invalid_argument("invalid_live_mode");
    return live_profile::options[static_cast<size_t>(mode)];
}
inline constexpr bool preparation_only(LiveMode mode) { return live_option(mode).prepares(); }
}
