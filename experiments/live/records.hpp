#pragma once
#include <algorithm>
#include <zlib.h>
#include "mastering.hpp"

namespace ps5::runtime::live_profile {
// The expected extent includes 17 complete rows of 128-pixel tiles.
inline constexpr uint64_t surface_size = 30 * 17 * 65536;
inline constexpr uint64_t first_color_offset = 4194304 + 65536;

inline constexpr uint64_t stream_offset = first_color_offset + 2 * surface_size;
inline constexpr uint64_t stream_size = 38 * 65536;
inline constexpr uint64_t static_address = services::DirectMemory::base + stream_offset + stream_size;

inline constexpr uint64_t shader_header = static_address + 65536;
inline constexpr uint64_t shader_code = shader_header + 65536;

inline constexpr uint64_t resource_workspace = services::Heap::base + 0x11430;
inline constexpr uint64_t application_storage = resource_workspace + 1804320;
inline constexpr uint64_t first_worker_data = application_storage + 4634048;
inline constexpr uint64_t resource_table = 0x2272580 + 680;
inline constexpr uint64_t resource_bytes = 256 * 7048;
inline constexpr uint64_t second_table = resource_table + 1806212;

inline constexpr uint64_t image_data = first_worker_data + 16 * 16;
inline constexpr uint64_t image_workspace = image_data + 112896;
inline constexpr uint64_t scanline_bytes = (800 * 4 + 1) * 540;
inline constexpr uint64_t pixel_address = image_workspace + ((scanline_bytes + 15) & ~uint64_t{15});
inline constexpr uint64_t input_address = shader_code + 65536;
inline constexpr uint64_t texture_address = input_address + 65536;
inline constexpr uint64_t texture_pitch = 832 * 4;
inline constexpr uint64_t texture_size = 28 * 65536;

inline bool verify_texture_release(cpu::Engine&, uint64_t pointer, uint64_t size);

// The decoder repeats a code length up to 138 times in its combined
// literal/distance table. Both the table and call frame are stack locals.
inline PlatformCall decoder_fill_run(uint64_t bias, uint64_t frame) {
    return {Service::fill_run, service_base + 2, bias + 0x19a075, frame - 8872,
            frame - 8768, 15, 318, 138};
}

inline void append_save_lookup(std::vector<PlatformCall>& launch, uint64_t bias, uint64_t frame) {
    const auto save = bias + 0x2d77670;
    launch.push_back({Service::save_create, user_trap + 48, bias + 0x1dedd,
                      frame - 584, save + 120, save + 40});
    launch.push_back({Service::format, user_trap + 50, bias + 0x1dc88,
                      frame - 264, frame - 80, bias + 0x21f12d7, 64, save + 120});
    launch.push_back({Service::save_stat, user_trap + 52, bias + 0x1e2a0,
                      frame - 232, frame - 200, frame - 80});
}

inline std::array<PlatformCall, 2> state_copy_sites(uint64_t bias, uint64_t frame) {
    // The guest builds both records in the parent stack frame after the joins.
    return {{
        {Service::copy, user_trap + 10, bias + 0x119fe9, frame - 35336,
         application_storage + 603752, frame - 35072, 35158},
        {Service::copy, user_trap + 10, bias + 0x11a83e, frame - 195144,
         application_storage + 1048, frame - 195112, 159760},
    }};
}

inline std::array<PlatformCall, 2> update_copy_sites(uint64_t bias, uint64_t main_sp) {
    // The guest passes the 36-byte record by value to its write-back helper.
    constexpr auto record = application_storage + 0xa8454;
    return {{
        {Service::copy, user_trap + 10, bias + 0x16576a, main_sp - 0x3a8, main_sp - 0x120, record, 36},
        {Service::copy, user_trap + 10, bias + 0x10273a, main_sp - 0x3b8, record, main_sp - 0x3a0, 36},
    }};
}

inline PlatformCall nested_gain_site(uint64_t bias, uint64_t frame) {
    const auto rsp = frame - 0x8aa8;
    return {Service::sampler_gain, user_trap + 30, bias + 0x184be, rsp, rsp + 32,
            bias + 0x1794a, 1};
}

inline PlatformCall nested_mixer_site(uint64_t bias, uint64_t frame) {
    const auto rsp = frame - 0x8a68;
    return {Service::mixer_gain, user_trap + 30, bias + 0x184be, rsp, rsp + 32,
            bias + 0x17aef, 1};
}

inline TextureSites texture_sites(uint64_t bias, uint64_t frame) {
    return {
        {Service::direct_allocate, user_trap + 76, bias + 0x1a105, frame - 360, frame - 280, 65536, texture_size},
        {Service::direct_label, user_trap + 78, bias + 0x1a14f, frame - 360, frame - 272, bias + 0x21f1df1, 32},
        {Service::direct_map, user_trap + 80, bias + 0x1a173, frame - 360, frame - 288, 65536, texture_size, frame - 272},
        {Service::fill, service_base + 2, bias + 0x47fb3, frame - 1608, frame - 1112, 0, 848},
        {Service::copy, user_trap + 10, bias + 0x1ce0f, frame - 216, 0},
        {Service::deallocate, free_trap, bias + 0x168995, frame - 56, 0},
        frame - 192
    };
}

inline TextureSites direct_sites(uint64_t bias, uint64_t frame) {
    auto sites = texture_sites(bias, frame + 240);
    sites.allocate.length = sites.map.length = 65536;
    const auto local = ((frame - 296) & ~uint64_t{31}) - 64;
    sites.registration = TextureSites::Registration{{}, {}, 0, 0, 0,
        {Service::default_owner, user_trap + 82, bias + 0x30c54,
         frame - 248, frame - 52, 0, 0, bias + 0x22ae0},
        {Service::max_name_length, user_trap + 84, bias + 0x2f5bf,
         local - 8, local + 28, 0, 0, bias + 0x22a60}};
    return sites;
}

inline TextureSites standalone_sites(uint64_t bias, uint64_t frame) {
    auto sites = texture_sites(bias, frame + 112);
    const auto local = ((frame - 424) & ~uint64_t{31}) - 64;
    sites.registration = TextureSites::Registration{
        {Service::default_owner, user_trap + 82, bias + 0x30e14,
         frame - 376, frame - 180, 0, 0, bias + 0x22ae0},
        {Service::max_name_length, user_trap + 84, bias + 0x2f9b0,
         local - 8, local + 28, 0, 0, bias + 0x22a60}, 0, 0, 0,
        {Service::default_owner, user_trap + 82, bias + 0x30d34,
         frame - 376, frame - 180, 0, 0, bias + 0x22ae0},
        {Service::max_name_length, user_trap + 84, bias + 0x2f780,
         local - 8, local + 28, 0, 0, bias + 0x22a60}};
    return sites;
}

inline TextureSites mapping_sites(uint64_t bias, uint64_t frame) {
    const auto sites = texture_sites(bias, frame + 128);
    const auto local = ((frame - 408) & ~uint64_t{31}) - 64;
    return {sites.allocate, sites.label, sites.map, sites.clear, sites.copy, {}, sites.row_pitch, TextureSites::Registration{
        {Service::default_owner, user_trap + 82, bias + 0x30d34,
         frame - 360, frame - 164, 0, 0, bias + 0x22ae0},
        {Service::max_name_length, user_trap + 84, bias + 0x2f780,
         local - 8, local + 28, 0, 0, bias + 0x22a60},
        application_storage + 2396328, 3200, 528}};
}

// After resolving the section names the guest maps the header, looks
// up the text length and maps the code. Destinations come from checked RETs.
inline std::vector<PlatformCall> pixel_shader_sites(uint64_t bias, uint64_t frame) {
    auto sites = texture_sites(bias, frame + 64);
    sites.allocate.length = sites.map.length = 65536;
    return {
        sites.allocate, sites.label, sites.map,
        {Service::copy, user_trap + 10, bias + 0x1ca3c, frame - 152, 0},
        {Service::compare, user_trap + 90, bias + 0x1c580, frame - 328, 0, bias + 0x21f13f2},
        {Service::compare, user_trap + 90, bias + 0x1c580, frame - 328, 1, bias + 0x21f13f2},
        sites.allocate, sites.label, sites.map,
        {Service::copy, user_trap + 10, bias + 0x1ca7d, frame - 152, 0},
        {Service::shader, user_trap + 92, bias + 0x1ca8e, frame - 152, frame - 16, 0, 0, bias + 0x22bd0}
    };
}

inline PlatformCall allocator_site(uint64_t bias, uint64_t rsp, uint64_t size) {
    return {Service::callback_allocate, allocation_trap, bias + 0x100d60, rsp,
            bias + 0x2d77938, bias + 0x2272580, size, bias + 0x2252620};
}

inline void records(std::vector<PlatformCall>& calls, Through through, uint64_t bias,
                    uint64_t frame, auto activate) {
    const auto save = bias + 0x2d77670;
    const auto attr = frame - 696, sp = frame - 760;
    calls.push_back({Service::attr_init, activate(Through::attr_init, 0x22527e0, "nsYoNRywwNg#C#D"),
                     bias + 0x170fe, sp, attr});
    if (through >= Through::attr_stack)
        calls.push_back({Service::attr_stack, activate(Through::attr_stack, 0x22527e8, "UTXzJbWhhTE#C#D"),
                         bias + 0x1710f, sp, attr, 0, 262144});
    if (through >= Through::thread_create)
        calls.push_back({Service::thread_create, activate(Through::thread_create, 0x22527f0, "6UgtwV+0zb4#C#D"),
                         bias + 0x1713b, sp, bias + 0x22724f8, attr, bias + 0x16640, bias + 0x21f1de2});
    if (through >= Through::attr_destroy)
        calls.push_back({Service::attr_destroy, activate(Through::attr_destroy, 0x22527f8, "62KCwEMmzcM#C#D"),
                         bias + 0x1714d, sp, attr});
    if (through >= Through::audio_zero)
        calls.push_back({Service::fill, service_base + 2, bias + 0x17160, sp, frame + 400, 0, 112});
    if (through >= Through::audio_copy)
        calls.push_back({Service::copy, user_trap + 10, bias + 0x11c4, frame + 8, bias + 0x2272590, frame + 400, 112});
    if (through >= Through::save_zero)
        calls.push_back({Service::fill, service_base + 2, bias + 0x1dcca, frame - 232, bias + 0x2d77670, 0, 32});
    if (through >= Through::save_name)
        calls.push_back({Service::strlcpy, activate(Through::save_name, 0x2252928, "SfQIZcqvvms#D#E"),
                         bias + 0x1dce2, frame - 232, bias + 0x2d77670, bias + 0x21f0e46, 32});
    if (through >= Through::dialog_module)
        calls.push_back({Service::sysmodule, user_trap + 12, bias + 0x1dcec, frame - 232, 160});
    if (through >= Through::save_user)
        calls.push_back({Service::initial_user, user_trap + 4, bias + 0x1dd0a, frame - 232, save + 32});
    if (through >= Through::save_data)
        calls.push_back({Service::save_data, activate(Through::save_data, 0x2252930, "TywrFKCoLGY#N#O"),
                         bias + 0x1dd2b, frame - 232, 0});
    if (through >= Through::common_dialog)
        calls.push_back({Service::common_dialog, activate(Through::common_dialog, 0x2252938, "uoUpLGNkygk#O#P"),
                         bias + 0x1dd48, frame - 232, 0});
    if (through >= Through::save_dialog)
        calls.push_back({Service::save_dialog, activate(Through::save_dialog, 0x2252940, "s9e3+YpRnzw#P#Q"),
                         bias + 0x1dd65, frame - 232, 0});
    if (through >= Through::mount_zero)
        calls.push_back({Service::fill, service_base + 2, bias + 0x1de7e, frame - 584, save + 40, 0, 80});
    if (through >= Through::save_mount)
        calls.push_back({Service::save_mount, activate(Through::save_mount, 0x2252950, "ZP4e7rlzOUk#N#O"),
                         bias + 0x1dedd, frame - 584, save + 120, save + 40});
    if (through >= Through::format)
        calls.push_back({Service::format, activate(Through::format, 0x2252920, "eLdDw6l0-bU#D#E"),
                         bias + 0x1dc88, frame - 264, frame - 80, bias + 0x21f12d7, 64, save + 120});
    if (through >= Through::save_stat)
        calls.push_back({Service::save_stat, activate(Through::save_stat, 0x2252948, "eV9wAD2riIA#C#D"),
                         bias + 0x1ddaa, frame - 232, frame - 200, frame - 80});
    if (through >= Through::save_unmount)
        calls.push_back({Service::save_unmount, activate(Through::save_unmount, 0x2252960, "uW4vfTwMQVo#N#O"),
                         bias + 0x1e02a, frame - 264, save + 120});
    const auto sp_uds = frame - 72;
    if (through >= Through::uds_module)
        calls.push_back({Service::sysmodule, user_trap + 12, bias + 0x15f48, sp_uds, 261});
    if (through >= Through::uds_zero)
        calls.push_back({Service::fill, service_base + 2, bias + 0x15f66, sp_uds, frame - 24, 0, 16});
    if (through >= Through::uds_initialize)
        calls.push_back({Service::uds_initialize, activate(Through::uds_initialize, 0x2252700, "sjaobBgqeB4#F#G"),
                         bias + 0x15f7f, sp_uds, frame - 24});
    if (through >= Through::uds_user)
        calls.push_back({Service::initial_user, user_trap + 4, bias + 0x15f88, sp_uds, frame - 28});
    if (through >= Through::uds_context)
        calls.push_back({Service::uds_context, activate(Through::uds_context, 0x2252710, "5zBnau1uIEo#F#G"),
                         bias + 0x15fc5, sp_uds, bias + 0x2271ce4});
    if (through >= Through::uds_handle)
        calls.push_back({Service::uds_handle, activate(Through::uds_handle, 0x2252718, "hT0IAEvN+M0#F#G"),
                         bias + 0x15fed, sp_uds, bias + 0x2271ce0});
    if (through >= Through::uds_register)
        calls.push_back({Service::uds_register, activate(Through::uds_register, 0x2252720, "tpFJ8LIKvPw#F#G"),
                         bias + 0x16014, sp_uds, 0});
    // Enter graphics setup only after the parent's checked registration
    // return. The session rejects quantum changes with multiple runnable contexts.
    if (through == Through::launch) calls.back().batch_after_return = 4096;
    const auto graphics = bias + 0x2d74320;
    if (through >= Through::graphics_zero)
        calls.push_back({Service::fill, service_base + 2, bias + 0x1a9b8, frame - 920, graphics + 1720, 0, 128});
    if (through >= Through::graphics_reset)
        calls.push_back({Service::fill, service_base + 2, bias + 0x1a9d2, frame - 920, graphics + 1592, 0, 128});
    if (through >= Through::protect_write) {
        const auto protect = activate(Through::protect_write, 0x22531a8, "vSMAm3cxYTY#C#D");
        calls.push_back({Service::protect_data, protect, bias + 0x21c41, frame - 952,
                         bias + 0x2254000, 18, 0x4c40});
        if (through >= Through::protect_read)
            calls.push_back({Service::protect_data, protect, bias + 0x21c6b, frame - 952,
                             bias + 0x225c000, 17, 0x69b0});
    }
    if (through >= Through::agc_init)
        calls.push_back({Service::agc_init, activate(Through::agc_init, 0x2252c10, "23LRUSvYu1M#B#C"),
                         bias + 0x21c82, frame - 952, bias + 0x2d77734});
    if (through >= Through::agc_defaults)
        calls.push_back({Service::agc_defaults, activate(Through::agc_defaults, 0x2252c40, "2JtWUUiYBXs#B#C"),
                         bias + 0x1e869, frame - 968, services::Defaults::public_base});
    if (through >= Through::agc_internal)
        calls.push_back({Service::agc_internal, activate(Through::agc_internal, 0x2252cb8, "wRbq6ZjNop4#B#C"),
                         bias + 0x21d09, frame - 968, services::Defaults::internal_base});
    if (through >= Through::agc_trinity)
        calls.push_back({Service::agc_trinity, activate(Through::agc_trinity, 0x2253028, "BfBDZGbti7A#B#C"),
                         bias + 0x21cb4, frame - 952, bias + 0x2d7773c});
    if (through >= Through::registration_query)
        calls.push_back({Service::registration_query,
                         activate(Through::registration_query, 0x2252ae0, "AOLcoIkQDgM#A#B"),
                         bias + 0x1aa22, frame - 920, frame - 368, 0, 0, bias + 0x22a40});
    const auto allocation = frame - 928;
    if (through >= Through::direct_allocate)
        calls.push_back({Service::direct_allocate,
                         activate(Through::direct_allocate, 0x2252770, "B+vc2AO2Zrc#C#D"),
                         bias + 0x1a105, allocation - 136, allocation - 56, 65536, 4194304});
    if (through >= Through::direct_label)
        calls.push_back({Service::direct_label, activate(Through::direct_label, 0x2252778, "xEszJVGpybs#D#E"),
                         bias + 0x1a14f, allocation - 136, allocation - 48, bias + 0x21f1df1, 32});
    if (through >= Through::direct_map)
        calls.push_back({Service::direct_map, activate(Through::direct_map, 0x2252780, "NcaWUxfMNIQ#C#D"),
                         bias + 0x1a173, allocation - 136, allocation - 64, 65536, 4194304, allocation - 48});

    const auto command = graphics + 72;
    if (through >= Through::first_clear)
        calls.push_back({Service::fill, service_base + 2, bias + 0x1b416, frame - 1192, frame - 1032, 0, 96});
    if (through >= Through::first_copy)
        calls.push_back({Service::copy, user_trap + 10, bias + 0x1b432, frame - 1192, command + 1152, frame - 1032, 96});
    if (through >= Through::second_clear)
        calls.push_back({Service::fill, service_base + 2, bias + 0x1b445, frame - 1192, frame - 1128, 0, 96});
    if (through >= Through::second_copy)
        calls.push_back({Service::copy, user_trap + 10, bias + 0x1b464, frame - 1192, command + 1056, frame - 1128, 96});
    const auto local = ((frame - 1240) & ~uint64_t{31}) - 64;
    if (through >= Through::default_owner)
        calls.push_back({Service::default_owner, activate(Through::default_owner, 0x2252a78, "F0ZXt5q0ZTA#A#B"),
                         bias + 0x30fd4, frame - 1192, frame - 996, 0, 0, bias + 0x22ae0});
    if (through >= Through::max_name_length)
        calls.push_back({Service::max_name_length, activate(Through::max_name_length, 0x2252a88, "uJziRsODk1c#A#B"),
                         bias + 0x2feff, local - 8, local + 28, 0, 0, bias + 0x22a60});
    if (through >= Through::sync_allocate)
        calls.push_back({Service::direct_allocate, user_trap + 76, bias + 0x1a105, allocation - 136,
                         allocation - 56, 65536, 65536});
    if (through >= Through::sync_label)
        calls.push_back({Service::direct_label, user_trap + 78, bias + 0x1a14f, allocation - 136,
                         allocation - 48, bias + 0x21f1df1, 32});
    if (through >= Through::sync_map)
        calls.push_back({Service::direct_map, user_trap + 80, bias + 0x1a173, allocation - 136,
                         allocation - 64, 65536, 65536, allocation - 48});
    if (through >= Through::sync_owner)
        calls.push_back({Service::default_owner, user_trap + 82, bias + 0x31194,
                         frame - 1192, frame - 996, 0, 0, bias + 0x22ae0});
    if (through >= Through::sync_limit)
        calls.push_back({Service::max_name_length, user_trap + 84, bias + 0x30260,
                         local - 8, local + 28, 0, 0, bias + 0x22a60});
    // The guest runs the same creation sequence for each display slot.
    // The second pass is enabled only after verifying the first pass.
    auto color_buffer = [&]() {
        if (through >= Through::layout_clear)
            calls.push_back({Service::fill, service_base + 2, bias + 0x2e604, frame - 2024, frame - 2000, 0, 848});
        if (through >= Through::layout_reset)
            calls.push_back({Service::fill, service_base + 2, bias + 0x47fb3, frame - 2392, frame - 2000, 0, 848});
        if (through >= Through::surface_size)
            calls.push_back({Service::fill, service_base + 2, bias + 0x47fb3, frame - 2616, frame - 2024, 0, 848});
        if (through >= Through::surface_allocate)
            calls.push_back({Service::direct_allocate, user_trap + 76, bias + 0x1a105, allocation - 136,
                             allocation - 56, 65536, surface_size});
        if (through >= Through::surface_label)
            calls.push_back({Service::direct_label, user_trap + 78, bias + 0x1a14f, allocation - 136,
                             allocation - 48, bias + 0x21f1df1, 32});
        if (through >= Through::surface_map)
            calls.push_back({Service::direct_map, user_trap + 80, bias + 0x1a173, allocation - 136,
                             allocation - 64, 65536, surface_size, allocation - 48});
        if (through >= Through::surface_registration) {
            calls.push_back({Service::default_owner, user_trap + 82, bias + 0x30e14,
                             frame - 1192, frame - 996, 0, 0, bias + 0x22ae0});
            calls.push_back({Service::max_name_length, user_trap + 84, bias + 0x2f9b0,
                             local - 8, local + 28, 0, 0, bias + 0x22a60});
        }
    };
    color_buffer();
    if (through >= Through::second_surface) color_buffer();
    if (through >= Through::video_attribute)
        calls.push_back({Service::video_attribute, activate(Through::video_attribute, 0x2252908, "PjS5uASwcV8#K#L"),
                         bias + 0x1ad1d, frame - 920, frame - 88});
    if (through >= Through::video_entries)
        calls.push_back({Service::fill, service_base + 2, bias + 0x1ad30, frame - 920, frame - 160, 0, 64});
    if (through >= Through::video_buffers)
        calls.push_back({Service::video_buffers, activate(Through::video_buffers, 0x2252910, "rKBUtgRrtbk#K#L"),
                         bias + 0x1add3, frame - 920, frame - 160, frame - 88});
    if (through >= Through::stream_allocate)
        calls.push_back({Service::direct_allocate, user_trap + 76, bias + 0x1a105, allocation - 136,
                         allocation - 56, 65536, stream_size});
    if (through >= Through::stream_label)
        calls.push_back({Service::direct_label, user_trap + 78, bias + 0x1a14f, allocation - 136,
                         allocation - 48, bias + 0x21f1df1, 32});
    if (through >= Through::stream_map)
        calls.push_back({Service::direct_map, user_trap + 80, bias + 0x1a173, allocation - 136,
                         allocation - 64, 65536, stream_size, allocation - 48});
    auto clear_view = [&] {
        calls.push_back({Service::fill, service_base + 2, bias + 0x1bf50, frame - 1112, frame - 1048, 0, 40});
    };
    auto describe_views = [&] {
        for (int i = 0; i < 2; ++i) {
            calls.push_back({Service::default_owner, user_trap + 82, bias + 0x30c54,
                             frame - 1192, frame - 996, 0, 0, bias + 0x22ae0});
            calls.push_back({Service::max_name_length, user_trap + 84, bias + 0x2f5bf,
                             local - 8, local + 28, 0, 0, bias + 0x22a60});
        }
    };
    if (through >= Through::stream_clear) clear_view();
    if (through >= Through::stream_records) clear_view();
    if (through >= Through::stream_views) {
        describe_views();
        calls.push_back({Service::copy, user_trap + 10, bias + 0x1af01, frame - 920,
                         frame - 352, bias + 0x21f4590, 192});
    }
    if (through >= Through::static_map) {
        calls.push_back({Service::direct_allocate, user_trap + 76, bias + 0x1a105, allocation - 136,
                         allocation - 56, 65536, 65536});
        calls.push_back({Service::direct_label, user_trap + 78, bias + 0x1a14f, allocation - 136,
                         allocation - 48, bias + 0x21f1df1, 32});
        calls.push_back({Service::direct_map, user_trap + 80, bias + 0x1a173, allocation - 136,
                         allocation - 64, 65536, 65536, allocation - 48});
    }
    if (through >= Through::static_copy) {
        clear_view();
        clear_view();
        describe_views();
        calls.push_back({Service::copy, user_trap + 10, bias + 0x1aff9, frame - 920,
                         static_address, frame - 352, 192});
    }
    if (through >= Through::resource_entry)
        calls.push_back({Service::copy, user_trap + 10, bias + 0xf86, frame - 968,
                         frame - 592, bias + 0x2264030 + 628 * 48, 48});
    if (through >= Through::first_name) {
        const auto compare = activate(Through::first_name, 0x2252918, "Ovb2dSJOAuE#D#E");
        auto check_name = [&](uint64_t offset, uint64_t key) {
            calls.push_back({Service::compare, compare, bias + 0x1c580, frame - 1096,
                             bias + 0x1c83f97 + offset, bias + key});
        };
        check_name(0, 0x21f13f2);
        if (through >= Through::sections) {
            check_name(1, 0x21f13f2);
            // The guest independently resolves the section pointer and size.
            for (unsigned pass = 0; pass < 2; ++pass)
                for (auto offset : {0, 1, 14}) check_name(offset, 0x21f3efe);
        }
        auto upload = [&](uint64_t ret, uint64_t dst, uint64_t src, uint64_t size) {
            calls.push_back({Service::direct_allocate, user_trap + 76, bias + 0x1a105, allocation - 136,
                             allocation - 56, 65536, 65536});
            calls.push_back({Service::direct_label, user_trap + 78, bias + 0x1a14f, allocation - 136,
                             allocation - 48, bias + 0x21f1df1, 32});
            calls.push_back({Service::direct_map, user_trap + 80, bias + 0x1a173, allocation - 136,
                             allocation - 64, 65536, 65536, allocation - 48});
            calls.push_back({Service::copy, user_trap + 10, bias + ret, frame - 920, dst, bias + src, size});
        };
        if (through >= Through::shader_header) {
            upload(0x1b0a2, shader_header, 0x1c83a20, 0x178);
            check_name(0, 0x21f13f2);
            check_name(1, 0x21f13f2);
        }
        if (through >= Through::shader_code)
            upload(0x1b101, shader_code, 0x1c83700, 0x320);
        if (through >= Through::shader)
            calls.push_back({Service::shader, activate(Through::shader, 0x2252e28, "f3dg2CSgRKY#B#C"),
                             bias + 0x1b122, frame - 920, graphics + 11424, shader_header,
                             shader_code, bias + 0x22bd0});
        if (through >= Through::shader_owner) {
            calls.push_back({Service::default_owner, user_trap + 82, bias + 0x30b74,
                             frame - 1192, frame - 996, 0, 0, bias + 0x22ae0});
            calls.push_back({Service::max_name_length, user_trap + 84, bias + 0x2f40f,
                             local - 8, local + 28, 0, 0, bias + 0x22a60});
        }
        if (through >= Through::shader_inputs)
            calls.push_back({Service::fill, service_base + 2, bias + 0x1b150, frame - 920, frame - 688, 0, 64});
        if (through >= Through::input_map) {
            calls.push_back({Service::direct_allocate, user_trap + 76, bias + 0x1a105, allocation - 136,
                             allocation - 56, 65536, 65536});
            calls.push_back({Service::direct_label, user_trap + 78, bias + 0x1a14f, allocation - 136,
                             allocation - 48, bias + 0x21f1df1, 32});
            calls.push_back({Service::direct_map, user_trap + 80, bias + 0x1a173, allocation - 136,
                             allocation - 64, 65536, 65536, allocation - 48});
        }
        if (through >= Through::graphics_callbacks) {
            calls.push_back({Service::fill, service_base + 2, bias + 0x1b28c, frame - 920, frame - 360, 0, 8});
            calls.push_back({Service::fill, service_base + 2, bias + 0x1b99f, frame - 952, frame + 72, 0, 264});
            calls.push_back({Service::copy, user_trap + 10, bias + 0x128c, frame + 8,
                             bias + 0x22726b8, frame + 72, 264});
        }
        if (through >= Through::callback_table)
            calls.push_back({Service::copy, user_trap + 10, bias + 0x12b7, frame + 8,
                             bias + 0x22727c0, frame + 32, 40});
        if (through >= Through::counter_frequency)
            calls.push_back({Service::counter_frequency,
                             activate(Through::counter_frequency, 0x2252880, "BNowx2l588E#C#D"),
                             bias + 0x18eb0, frame + 696, 0});
        if (through >= Through::system_status)
            calls.push_back({Service::system_status,
                             activate(Through::system_status, 0x2252888, "rPo6tV8D9bM#J#K"),
                             bias + 0x18ec3, frame + 696, frame + 25640});
        if (through >= Through::resource_fill)
            calls.push_back({Service::fill, service_base + 2, bias + 0x100c61, frame + 664,
                             bias + 0x2272580 + 9031752, 255, 1024});
        if (through >= Through::first_lookup)
            calls.push_back({Service::copy, user_trap + 10, bias + 0xf86, frame + 504,
                             frame + 600, bias + 0x2264030 + 254 * 48, 48});
        if (through >= Through::resource_lookups)
            calls.push_back({Service::copy, user_trap + 10, bias + 0xf86, frame + 488,
                             frame + 600, bias + 0x2264030 + 179 * 48, 48});
        if (through >= Through::resource_allocation)
            calls.push_back({Service::allocate, allocation_trap, bias + 0x58dd, frame + 248,
                             0, 0, 1804320, 0, through == Through::launch ? 16384u : 4096u});
        if (through >= Through::bulk_copy)
            calls.push_back({Service::bulk_copy, user_trap + 10, bias + 0x428e, frame + 536,
                             bias + resource_table + 4, resource_workspace + 32, resource_bytes});
        if (through >= Through::resource_tables) {
            auto reset_index = [&](uint64_t table) {
                calls.push_back({Service::fill, service_base + 2, bias + 0x42ff, frame + 536,
                                 bias + table + resource_bytes + 4, 255, 1920});
            };
            reset_index(resource_table);
            calls.push_back({Service::copy, user_trap + 10, bias + 0x428e, frame + 536,
                             bias + second_table + 4, bias + 0x1168100 + 16, 6 * 7048});
            reset_index(second_table);
        }
        if (through >= Through::callback_allocation)
            calls.push_back(allocator_site(bias, frame + 72, 4634048));
        if (through >= Through::application_storage)
            calls.push_back({Service::bulk_zero, service_base + 2, bias + 0x15f573, frame + 104,
                             application_storage, 0, 4634048});
        const unsigned workers = through >= Through::worker_group ? 16 : 1;
        for (unsigned i = 0; i < workers; ++i) {
            const uint64_t child_top = 0x68042000 + i * 0x50000;
            if (through >= Through::operator_new)
                calls.push_back({Service::operator_new, activate(Through::operator_new, 0x2253288, "fJnpuVVBbKk#D#E"),
                                 bias + 0x168259, frame - 88, 0, 0, 16});
            if (through >= Through::thread_pad_construct)
                calls.push_back({Service::thread_pad_construct,
                                 activate(Through::thread_pad_construct, 0x2253290, "dGYo9mE8K2A#D#E"),
                                 bias + 0x16831d, frame - 200, frame - 88});
            if (through >= Through::thread_pad_launch)
                calls.push_back({Service::thread_pad_launch,
                                 activate(Through::thread_pad_launch, 0x2253280, "xZqiZvmcp9k#D#E"),
                                 bias + 0x1681f8, frame - 120, frame - 88, frame + 416, bias + 0x168380});
            if (through >= Through::thread_pad_release)
                calls.push_back({Service::thread_pad_release,
                                 activate(Through::thread_pad_release, 0x2253298, "a-z7wxuYO2E#D#E"),
                                 bias + 0x1684a4, child_top - 104, frame - 88});
            if (through >= Through::thread_pad_destroy)
                calls.push_back({Service::thread_pad_destroy,
                                 activate(Through::thread_pad_destroy, 0x22532a0, "gjLRZgfb3i0#D#E"),
                                 bias + 0x168604, frame - 184, frame - 88});
        }
        if (through >= Through::resource_reader) {
            calls.push_back({Service::bulk_zero, service_base + 2, bias + 0x15f688, frame + 104,
                             application_storage + 2392336, 0, 1694176});
            calls.push_back({Service::copy, user_trap + 10, bias + 0xf86, frame - 104,
                             frame + 40, bias + 0x2264030 + 114 * 48, 48});
            calls.push_back({Service::fill, service_base + 2, bias + 0x1816e3, frame - 584,
                             frame - 356, 0, 12});
            calls.push_back({Service::allocate, allocation_trap, bias + 0x16a235, frame - 664,
                             0, 0, 18568});
        }
        if (through >= Through::reader_free)
            calls.push_back({Service::deallocate, activate(Through::reader_free, 0x2252698, "tIhsqj0qsFE#D#E"),
                             bias + 0x181c91, frame - 632, first_worker_data + 16 * 16});
        if (through >= Through::image_header)
            calls.push_back({Service::fill, service_base + 2, bias + 0x1923ad, frame - 1992,
                             frame - 1843, 0, 3});
        if (through >= Through::image_data)
            calls.push_back({Service::reallocate,
                             activate(Through::image_data, 0x22526c0, "Y7aJ1uydPMo#D#E"),
                             bias + 0x192e3f, frame - 1992, 0, 0, 112888});
        if (through >= Through::image_workspace) {
            calls.push_back({Service::copy, user_trap + 10, bias + 0x19411f, frame - 2056,
                             image_data, bias + 0xb78800 + 62, 112888});
            calls.push_back({Service::allocate, allocation_trap, bias + 0x16a235, frame - 6200,
                             0, 0, scanline_bytes});
        }
        if (through >= Through::image_inflate) {
            // Each dynamic DEFLATE block builds a code-length table,
            // followed by literal/length and distance tables.
            auto table = [&](uint64_t address) {
                calls.push_back({Service::fill, service_base + 2, bias + 0x19997a, frame - 9112,
                                 frame - 9040, 0, 68});
                calls.push_back({Service::fill, service_base + 2, bias + 0x19998d, frame - 9112,
                                 address, 0, 1024});
            };
            for (unsigned i = 0; i < 3; ++i) {
                calls.push_back({Service::fill, service_base + 2, bias + 0x199df5, frame - 8872,
                                 frame - 8800, 0, 19});
                table(frame - 8300);
                calls.push_back(decoder_fill_run(bias, frame));
                table(frame - 6052);
                table(frame - 4032);
            }
        }
        if (through >= Through::image_pixels) {
            calls.push_back({Service::deallocate, free_trap, bias + 0x193003, frame - 1992, image_data});
            calls.push_back({Service::allocate, allocation_trap, bias + 0x16a235, frame - 2584,
                             0, 0, 800 * 540 * 4, 0, 16384});
        }
        if (through >= Through::image_release) {
            calls.push_back({Service::deallocate, free_trap, bias + 0x19326a, frame - 1992, image_workspace});
            for (auto pc : {0x192306, 0x19231f, 0x192338})
                calls.push_back({Service::deallocate, free_trap, bias + pc, frame - 792, 0});
        }
        if (through >= Through::texture_layout)
            calls.push_back({Service::fill, service_base + 2, bias + 0x47fb3, frame - 1656,
                             frame - 1280, 0, 848});
        const auto sites = texture_sites(bias, frame);
        if (through >= Through::texture_map)
            calls.insert(calls.end(), {sites.allocate, sites.label, sites.map, sites.clear});
        if (through >= Through::texture_upload) {
            auto copy = sites.copy;
            copy.length = 3200;
            for (uint64_t y = 0; y < 540; ++y) {
                copy.output = texture_address + y * texture_pitch;
                copy.source = pixel_address + y * copy.length;
                calls.push_back(copy);
            }
        }
        if (through == Through::launch) {
            calls.push_back(sites.release);
            calls.back().output = pixel_address;
            calls.back().before_free = verify_texture_release;
            calls.push_back({Service::allocate, allocation_trap, bias + 0x58dd, frame - 344,
                             0, 0, 565184});
        }
    }
}

inline bool verify_texture_layout(const Result& result, uint64_t frame) {
    const auto& r = result.exit.state;
    return r.rdi == texture_size && r.rsi == 65536 && r.rdx == 12 && r.rcx == frame - 280 &&
           result.allocation == pixel_address;
}

inline bool verify_texture_map(cpu::Engine& engine, const cpu::Registers& r, uint64_t frame) {
    // The current row and pitch are adjacent 32-bit locals in the caller.
    std::array<uint8_t, 8> locals{};
    return r.rdi == texture_address && r.rsi == pixel_address && r.rdx == 3200 &&
           engine.gpu_readable(texture_address, texture_size) &&
           engine.memory().read(frame - 192, locals) == cpu::CopyResult::ok &&
           std::bit_cast<std::array<uint32_t, 2>>(locals) == std::array<uint32_t, 2>{0, 832};
}

inline bool verify_texture_rows(cpu::GuestMemory& memory) {
    // Read only the active source pixels. The remaining expected bytes stay
    // zero so the comparison also covers every byte of destination padding.
    std::array<uint8_t, texture_pitch> expected{}, actual{};
    for (uint64_t y = 0; y < 540; ++y) {
        if (memory.read(pixel_address + y * 3200, std::span(expected).first(3200)) != cpu::CopyResult::ok ||
            memory.read(texture_address + y * texture_pitch, actual) != cpu::CopyResult::ok ||
            actual != expected) return false;
    }
    return true;
}

inline bool verify_texture_release(cpu::Engine& engine, uint64_t pointer, uint64_t size) {
    return pointer == pixel_address && size == 540 * 3200 &&
           engine.gpu_readable(texture_address, texture_size) && verify_texture_rows(engine.memory());
}

inline bool verify_records(cpu::Engine& engine, const Result& result, Through through,
                           uint64_t bias, uint64_t frame) {
    auto& memory = engine.memory();
    const auto& r = result.exit.state;
    auto next = [&](std::string_view module, std::string_view symbol, uint64_t slot, uint64_t ret, uint64_t sp) {
        return result.target_identity && result.target_identity->module == module && result.target == symbol &&
               result.slot == bias + slot && result.return_pc == bias + ret && r.rsp == sp;
    };
    auto read = [&](uint64_t addr, auto expected) {
        std::array<uint8_t, sizeof(expected)> bytes{};
        return memory.read(addr, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<decltype(expected)>(bytes) == expected;
    };
    const auto sp = frame - 760, attr = frame - 696;
    if (through <= Through::attr_destroy && !read(attr, uint64_t(through < Through::attr_destroy))) return false;
    if (through >= Through::thread_create && result.thread_status != services::thread_eagain) return false;
    if (through >= Through::resource_fill) {
        // The caller now reuses both temporary stack tables. Check the
        // published callbacks directly, including all silent audio entries.
        if (!read(bias + 0x2272590, std::array<uint64_t, 14>{
                bias + 0x17640, bias + 0x175f0, bias + 0x16620, bias + 0x177e0,
                bias + 0x178c0, bias + 0x17910, bias + 0x17970, bias + 0x17a00,
                bias + 0x17b10, bias + 0x17790, bias + 0x17ac0, bias + 0x17a40,
                bias + 0x16990, bias + 0x16990})) return false;
    } else if (through >= Through::audio_copy) {
        std::array<uint8_t, 112> source{};
        if (memory.read(frame + 400, source) != cpu::CopyResult::ok || !read(bias + 0x2272590, source)) return false;
    }
    const auto save = bias + 0x2d77670;
    if (result.save_dialog_loaded != (through >= Through::dialog_module) ||
        result.save_data_initialized != (through >= Through::save_data) ||
        result.common_initialized != (through >= Through::common_dialog) ||
        result.save_dialog_initialized != (through >= Through::save_dialog) ||
        (through >= Through::save_user && !read(save + 32, uint32_t{1}))) return false;
    constexpr auto uds = "libSceNpUniversalDataSystem.prx";
    if (result.uds_registered != (through >= Through::uds_register) ||
        (through >= Through::uds_context && !read(bias + 0x2271ce4, uint32_t{1})) ||
        (through >= Through::uds_handle && !read(bias + 0x2271ce0, uint32_t{1}))) return false;
    const auto graphics = bias + 0x2d74320;
    if (through >= Through::graphics_zero && !read(graphics + 1720, std::array<uint8_t, 128>{})) return false;
    if (through >= Through::graphics_reset &&
        (!read(graphics + 1592, std::array<uint8_t, 128>{}) || !read(graphics, uint32_t{1}))) return false;
    if (through >= Through::protect_write && !engine.gpu_readable(bias + 0x2254000, 0x8000)) return false;
    if (through >= Through::protect_read && !engine.gpu_readable(bias + 0x225c000, 0x8000)) return false;
    if (through >= Through::agc_defaults &&
        !read(bias + 0x226eb90, std::array<uint32_t, 2>{0x202, 0x00cc0010})) return false;
    if (through >= Through::agc_internal &&
        !read(bias + 0x226f270, std::array<uint32_t, 2>{0x216, UINT32_MAX})) return false;
    if (through >= Through::agc_internal && !read(bias + 0x226f340, uint64_t{0x262})) return false;
    if (result.video_buffers_registered != (through >= Through::video_buffers)) return false;
    if (result.agc_initialized != (through >= Through::agc_init)) return false;
    const auto command = graphics + 72;
    const auto local = ((frame - 1240) & ~uint64_t{31}) - 64;
    if (through >= Through::direct_map && !engine.gpu_readable(services::DirectMemory::base, 4194304)) return false;
    if (through >= Through::first_copy && !read(command + 1152, std::array<uint8_t, 96>{})) return false;
    if (through >= Through::second_copy && !read(command + 1056, std::array<uint8_t, 96>{})) return false;
    if (through >= Through::sync_map &&
        (!read(bias + 0x2d76f98, uint64_t{0x52400000}) || !read(0x52400000, uint64_t{2}) ||
         !engine.gpu_readable(0x52400000, 65536))) return false;
    switch (through) {
    case Through::first_clear:
    case Through::second_clear: {
        const bool first = through == Through::first_clear;
        return next("libc.prx", "Q3VBxCXhUHs#D#E", 0x2252680, first ? 0x1b432 : 0x1b464, frame - 1192) &&
               r.rdi == command + (first ? 1152 : 1056) && r.rsi == frame - (first ? 1032 : 1128) &&
               r.rdx == 96 && read(r.rsi, std::array<uint8_t, 96>{});
    }
    case Through::first_copy:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1b445, frame - 1192) &&
               r.rdi == frame - 1128 && !r.rsi && r.rdx == 96;
    case Through::second_copy:
        return next("libSceAgcDriver.prx", "F0ZXt5q0ZTA#A#B", 0x2252a78, 0x30fd4, frame - 1192) &&
               r.rdi == frame - 996;
    case Through::default_owner:
        return next("libSceAgcDriver.prx", "uJziRsODk1c#A#B", 0x2252a88, 0x2feff, local - 8) &&
               r.rdi == local + 28;
    case Through::max_name_length:
        return next("libkernel.prx", "B+vc2AO2Zrc#C#D", 0x2252770, 0x1a105, frame - 1064) &&
               r.rdi == 65536 && r.rsi == 65536 && r.rdx == 12 && r.rcx == frame - 984;
    case Through::sync_allocate:
        return next("libc.prx", "xEszJVGpybs#D#E", 0x2252778, 0x1a14f, frame - 1064) &&
               r.rdi == frame - 976 && r.rsi == 32 && r.rdx == bias + 0x21f1df1 &&
               r.rcx == 1 && r.r8 == 64 && !(r.rax & 255) && read(frame - 984, uint64_t{4194304});
    case Through::sync_label:
        return next("libkernel.prx", "NcaWUxfMNIQ#C#D", 0x2252780, 0x1a173, frame - 1064) &&
               r.rdi == frame - 992 && r.rsi == 65536 && r.rdx == 50 && !r.rcx && r.r8 == 4194304 &&
               r.r9 == 65536 && read(r.rsp + 8, frame - 976) && read(r.rdi, uint64_t{});
    case Through::sync_map:
        return next("libSceAgcDriver.prx", "F0ZXt5q0ZTA#A#B", 0x2252a78, 0x31194, frame - 1192) &&
               r.rdi == frame - 996;
    case Through::sync_owner:
        return next("libSceAgcDriver.prx", "uJziRsODk1c#A#B", 0x2252a88, 0x30260, local - 8) &&
               r.rdi == local + 28;
    case Through::launch:
        // Never compare against freed heap bytes. An unqualified next trap
        // remains diagnostic, even after the upload and release returned.
        return false;
    case Through::texture_upload: {
        if (!next("libc.prx", "tIhsqj0qsFE#D#E", 0x2252698, 0x168995, frame - 56) ||
            r.rdi != pixel_address || result.allocation != pixel_address ||
            !engine.gpu_readable(texture_address, texture_size)) return false;
        return verify_texture_rows(memory);
    }
    case Through::texture_map:
        return next("libc.prx", "Q3VBxCXhUHs#D#E", 0x2252680, 0x1ce0f, frame - 216) &&
               verify_texture_map(engine, r, frame);
    case Through::texture_layout:
        return next("libkernel.prx", "B+vc2AO2Zrc#C#D", 0x2252770, 0x1a105, frame - 360) &&
               verify_texture_layout(result, frame);
    case Through::image_release:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x47fb3, frame - 1656) &&
               r.rdi == frame - 1280 && !r.rsi && r.rdx == 848 &&
               result.allocation == pixel_address && read(frame - 128, pixel_address) &&
               read(frame - 132, uint32_t{800}) && read(frame - 136, uint32_t{540});
    case Through::image_pixels: {
        if (!next("libc.prx", "tIhsqj0qsFE#D#E", 0x2252698, 0x19326a, frame - 1992) ||
            r.rdi != image_workspace || result.allocation != pixel_address) return false;
        // Reapply the PNG filters to guest-produced RGBA8. Read-only
        // comparison against the scanlines at the point of their release.
        // https://www.w3.org/TR/png-3/#9Filters
        std::array<uint8_t, 3200> prior{}, row{};
        std::array<uint8_t, 3201> scanline{};
        for (size_t y = 0; y < 540; ++y) {
            if (memory.read(image_workspace + y * scanline.size(), scanline) != cpu::CopyResult::ok ||
                memory.read(pixel_address + y * row.size(), row) != cpu::CopyResult::ok) return false;
            for (size_t x = 0; x < row.size(); ++x) {
                const int a = x < 4 ? 0 : row[x - 4], b = prior[x], c = x < 4 ? 0 : prior[x - 4];
                int prediction{};
                switch (scanline[0]) {
                case 0: break;
                case 1: prediction = a; break;
                case 2: prediction = b; break;
                case 3: prediction = (a + b) / 2; break;
                case 4: {
                    const auto da = std::abs(b - c), db = std::abs(a - c), dc = std::abs(a + b - 2 * c);
                    prediction = da <= db && da <= dc ? a : db <= dc ? b : c;
                    break;
                }
                default: return false;
                }
                if (uint8_t(row[x] - prediction) != scanline[x + 1]) return false;
            }
            prior = row;
        }
        return true;
    }
    case Through::image_inflate: {
        if (!next("libc.prx", "tIhsqj0qsFE#D#E", 0x2252698, 0x193003, frame - 1992) ||
            r.rdi != image_data || result.allocation != image_workspace ||
            !read(frame - 1856, uint32_t{scanline_bytes})) return false;
        // Check the guest's output independently. Never write reference
        // pixels to the guest, to a display, or to the filesystem.
        std::vector<uint8_t> compressed(112888), expected(scanline_bytes), actual(scanline_bytes);
        uLongf size = expected.size();
        return memory.read(bias + 0xb78800 + 62, compressed) == cpu::CopyResult::ok &&
               uncompress(expected.data(), &size, compressed.data(), compressed.size()) == Z_OK &&
               size == actual.size() && memory.read(image_workspace, actual) == cpu::CopyResult::ok &&
               actual == expected;
    }
    case Through::image_workspace:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x199df5, frame - 8872) &&
               r.rdi == frame - 8800 && !r.rsi && r.rdx == 19 &&
               result.allocation == image_workspace && read(frame - 1888, uint32_t{112888}) &&
               read(frame - 1856, uint32_t{scanline_bytes});
    case Through::image_data:
        return next("libc.prx", "Q3VBxCXhUHs#D#E", 0x2252680, 0x19411f, frame - 2056) &&
               result.allocation == first_worker_data + 16 * 16 && r.rdi == *result.allocation &&
               r.rsi == bias + 0xb78800 + 62 && r.rdx == 112888 &&
               read(frame - 1960, *result.allocation);
    case Through::image_header:
        return next("libc.prx", "Y7aJ1uydPMo#D#E", 0x22526c0, 0x192e3f, frame - 1992) &&
               !r.rdi && r.rsi == 112888 && read(frame - 1888, uint32_t{}) &&
               read(frame - 1892, uint32_t{112888});
    case Through::reader_free:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1923ad, frame - 1992) &&
               r.rdi == frame - 1843 && !r.rsi && r.rdx == 3 && !result.allocation;
    case Through::resource_reader:
        return next("libc.prx", "tIhsqj0qsFE#D#E", 0x2252698, 0x181c91, frame - 632) &&
               result.allocation == first_worker_data + 16 * 16 && r.rdi == *result.allocation &&
               read(frame - 356, uint32_t{8}) &&
               read(application_storage + 2392336, uint64_t{}) &&
               read(application_storage + 2392336 + 1694176 - 8, uint64_t{});
    case Through::worker_group:
        for (unsigned i = 0; i < 16; ++i) {
            const uint64_t tls = 0x68000000 + i * 0x50000;
            const uint64_t payload = first_worker_data + i * 16;
            if (!read(frame + 512 + 8 * i, tls) || !read(tls, tls) ||
                !read(tls + 0x42000 - 72, payload) || !read(payload, uint32_t(i)) ||
                !read(payload + 8, bias + 0x159540)) return false;
        }
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x15f688, frame + 104) &&
               r.rdi == application_storage + 2392336 && !r.rsi && r.rdx == 1694176 &&
               read(frame + 428, uint32_t{16});
    case Through::thread_pad_destroy:
        return next("libc.prx", "fJnpuVVBbKk#D#E", 0x2253288, 0x168259, frame - 88) &&
               r.rdi == 16 && r.fs == 0x60000000 &&
               read(frame + 512, uint64_t{0x68000000}) && read(frame + 428, uint32_t{1}) &&
               read(0x68042000 - 72, first_worker_data);
    case Through::thread_pad_release:
        return next("libc.prx", "gjLRZgfb3i0#D#E", 0x22532a0, 0x168604, frame - 184) &&
               r.rdi == frame - 88 && r.fs == 0x60000000 &&
               read(frame + 416, uint64_t{0x68000000}) && read(r.rdi + 24, uint8_t{1}) &&
               read(0x68042000 - 72, first_worker_data);
    case Through::thread_pad_launch:
        return next("libc.prx", "a-z7wxuYO2E#D#E", 0x2253298, 0x1684a4, 0x68042000 - 104) &&
               r.rdi == frame - 88 && r.fs == 0x68000000 &&
               read(r.fs, r.fs) && read(frame + 416, r.fs) &&
               read(r.rdi + 24, uint8_t{}) && read(r.rdi + 32, uint64_t{}) &&
               read(0x68042000 - 72, first_worker_data);
    case Through::thread_pad_construct:
        return next("libc.prx", "xZqiZvmcp9k#D#E", 0x2253280, 0x1681f8, frame - 120) &&
               r.rdi == frame - 88 && r.rsi == frame + 416 &&
               read(r.rdi, bias + 0x2252610) && read(bias + 0x2252610, bias + 0x168380) &&
               read(r.rdi + 8, uint64_t{1}) && read(r.rdi + 16, uint64_t{2}) &&
               read(r.rdi + 24, uint8_t{}) && read(r.rdi + 32, first_worker_data);
    case Through::operator_new:
        return next("libc.prx", "dGYo9mE8K2A#D#E", 0x2253290, 0x16831d, frame - 200) &&
               r.rdi == frame - 88 && result.allocation == first_worker_data &&
               read(first_worker_data, uint32_t{}) && read(first_worker_data + 8, bias + 0x159540);
    case Through::application_storage:
        return next("libc.prx", "fJnpuVVBbKk#D#E", 0x2253288, 0x168259, frame - 88) &&
               r.rdi == 16 && result.allocation == application_storage &&
               read(bias + 0x2e76748, application_storage) &&
               read(bias + 0x2272580 + 11541512, application_storage) &&
               read(application_storage, uint64_t{}) &&
               read(application_storage + 4634048 - 8, uint64_t{});
    case Through::callback_allocation:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x15f573, frame + 104) &&
               result.allocation == resource_workspace + 1804320 && r.rdi == *result.allocation &&
               !r.rsi && r.rdx == 4634048 && read(frame + 240, *result.allocation);
    case Through::resource_tables:
        return next("libc.prx", "gQX+4GDQjpM#D#E", 0x2252690, 0x100d60, frame + 72) &&
               r.rdi == 4634048 && r.rax == allocation_trap &&
               read(bias + 0x2272580 + 648, allocation_trap) &&
               read(bias + 0x2252620, allocation_trap) &&
               read(bias + resource_table, uint16_t{256}) && read(bias + second_table, uint16_t{6});
    case Through::bulk_copy: {
        const auto table = bias + resource_table;
        if (!next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x42ff, frame + 536) ||
            r.rdi != table + 4 + resource_bytes || r.rsi != 255 || r.rdx != 1920 ||
            result.allocation != resource_workspace || !read(table, uint16_t{256})) return false;
        std::array<uint8_t, 2048> chunk{};
        static_assert(resource_bytes % chunk.size() == 0);
        for (size_t i = 0; i < resource_bytes; i += chunk.size()) {
            if (memory.read(resource_workspace + 32 + i, chunk) != cpu::CopyResult::ok ||
                !read(table + 4 + i, chunk)) return false;
        }
        return true;
    }
    case Through::resource_allocation:
        return next("libc.prx", "Q3VBxCXhUHs#D#E", 0x2252680, 0x428e, frame + 536) &&
               result.allocation == resource_workspace &&
               r.rdi == bias + resource_table + 4 && r.rsi == *result.allocation + 32 &&
               r.rdx == resource_bytes;
    case Through::first_lookup:
        return next("libc.prx", "Q3VBxCXhUHs#D#E", 0x2252680, 0xf86, frame + 488) &&
               r.rdi == frame + 600 && r.rsi == bias + 0x2264030 + 179 * 48 && r.rdx == 48 &&
               read(bias + 0x2272580 + 9031744, bias + 0x1b29000 + 12);
    case Through::resource_lookups:
        return next("libc.prx", "gQX+4GDQjpM#D#E", 0x2252690, 0x58dd, frame + 248) &&
               r.rdi == 1804320 && read(bias + 0x2272580 + 9032776, bias + 0x150c100 + 12);
    case Through::system_status:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x100c61, frame + 664) &&
               r.rdi == bias + 0x2272580 + 9031752 && r.rsi == 255 && r.rdx == 1024 &&
               read(frame + 25640, std::array<uint8_t, 136>{}) &&
               read(bias + 0x2d77938, bias + 0x2272580);
    case Through::resource_fill: {
        std::array<uint8_t, 1024> filled;
        filled.fill(255);
        return next("libc.prx", "Q3VBxCXhUHs#D#E", 0x2252680, 0xf86, frame + 504) &&
               r.rdi == frame + 600 && r.rsi == bias + 0x2264030 + 254 * 48 && r.rdx == 48 &&
               read(bias + 0x2272580 + 9031752, filled);
    }
    case Through::counter_frequency:
        return next("libSceSystemService.prx", "rPo6tV8D9bM#J#K", 0x2252888, 0x18ec3, frame + 696) &&
               r.rdi == frame + 25640 && read(bias + 0x2b124e0, services::Counter::frequency());
    case Through::callback_table:
        return next("libkernel.prx", "BNowx2l588E#C#D", 0x2252880, 0x18eb0, frame + 696) &&
               read(bias + 0x22727c0, std::array<uint64_t, 5>{
                   bias + 0x1e780, bias + 0x1e760, bias + 0x1e7f0, bias + 0x1e800, bias + 0x1e810});
    case Through::input_map:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1b28c, frame - 920) &&
               r.rdi == frame - 360 && !r.rsi && r.rdx == 8 && engine.gpu_readable(input_address, 65536);
    case Through::graphics_callbacks: {
        std::array<uint8_t, 264> table{};
        return next("libc.prx", "Q3VBxCXhUHs#D#E", 0x2252680, 0x12b7, frame + 8) &&
               r.rdi == bias + 0x22727c0 && r.rsi == frame + 32 && r.rdx == 40 &&
               memory.read(frame + 72, table) == cpu::CopyResult::ok && read(bias + 0x22726b8, table) &&
               read(frame + 104, bias + 0x1c7e0);
    }
    case Through::shader_owner:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1b150, frame - 920) &&
               r.rdi == frame - 688 && !r.rsi && r.rdx == 64;
    case Through::shader_inputs:
        return next("libkernel.prx", "B+vc2AO2Zrc#C#D", 0x2252770, 0x1a105, frame - 1064) &&
               r.rdi == 65536 && r.rsi == 65536 && r.rdx == 12 && r.rcx == frame - 984 &&
               read(frame - 664, uint8_t{2}) && read(frame - 656, shader_header + 0x90);
    case Through::shader:
        return next("libSceAgcDriver.prx", "F0ZXt5q0ZTA#A#B", 0x2252a78, 0x30b74, frame - 1192) &&
               r.rdi == frame - 996 && read(graphics + 11424, shader_header) &&
               read(frame - 868, uint32_t{}) && read(shader_header + 16, shader_code) &&
               read(shader_header + 32, shader_header + 0xa0) &&
               read(shader_header + 0xa4, uint32_t(shader_code >> 8));
    case Through::shader_header:
    case Through::shader_code: {
        std::array<uint8_t, 0x178> header{};
        if (!engine.gpu_readable(shader_header, 65536) || !read(frame - 848, shader_header) ||
            memory.read(bias + 0x1c83a20, header) != cpu::CopyResult::ok || !read(shader_header, header))
            return false;
        if (through == Through::shader_header)
            return next("libkernel.prx", "B+vc2AO2Zrc#C#D", 0x2252770, 0x1a105, frame - 1064) &&
                   r.rdi == 65536 && r.rsi == 65536 && r.rdx == 12 && r.rcx == frame - 984 &&
                   read(frame - 856, uint64_t{0x320});
        std::array<uint8_t, 0x320> code{};
        return next("libSceAgc.prx", "f3dg2CSgRKY#B#C", 0x2252e28, 0x1b122, frame - 920) &&
               r.rdi == graphics + 11424 && r.rsi == shader_header && r.rdx == shader_code &&
               engine.gpu_readable(shader_code, 65536) && read(frame - 864, shader_code) &&
               memory.read(bias + 0x1c83700, code) == cpu::CopyResult::ok && read(shader_code, code);
    }
    case Through::first_name:
        return next("libc.prx", "Ovb2dSJOAuE#D#E", 0x2252918, 0x1c580, frame - 1096) &&
               r.rdi == bias + 0x1c83f98 && r.rsi == bias + 0x21f13f2;
    case Through::sections:
        return next("libkernel.prx", "B+vc2AO2Zrc#C#D", 0x2252770, 0x1a105, frame - 1064) &&
               r.rdi == 65536 && r.rsi == 65536 && r.rdx == 12 && r.rcx == frame - 984 &&
               read(frame - 824, bias + 0x1c83700) && read(frame - 832, bias + 0x1c83a20) &&
               read(frame - 840, uint64_t{0x178});
    case Through::resource_entry:
        return next("libc.prx", "Ovb2dSJOAuE#D#E", 0x2252918, 0x1c580, frame - 1096) &&
               r.rdi == bias + 0x1c83f97 && r.rsi == bias + 0x21f13f2 &&
               read(frame - 584, bias + 0x1c83600) && read(r.rdi, uint8_t{});
    case Through::stream_records:
        return next("libSceAgcDriver.prx", "F0ZXt5q0ZTA#A#B", 0x2252a78, 0x30c54, frame - 1192) &&
               r.rdi == frame - 996;
    case Through::stream_views: {
        std::array<uint8_t, 192> original{};
        return next("libkernel.prx", "B+vc2AO2Zrc#C#D", 0x2252770, 0x1a105, frame - 1064) &&
               r.rdi == 65536 && r.rsi == 65536 && r.rdx == 12 && r.rcx == frame - 984 &&
               memory.read(bias + 0x21f4590, original) == cpu::CopyResult::ok && read(frame - 352, original);
    }
    case Through::static_map:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1bf50, frame - 1112) &&
               r.rdi == frame - 1048 && !r.rsi && r.rdx == 40 && read(bias + 0x2d77640, static_address) &&
               engine.gpu_readable(static_address, 65536) && read(frame - 1064, graphics + 36);
    case Through::static_copy: {
        std::array<uint8_t, 192> original{};
        return next("libc.prx", "Q3VBxCXhUHs#D#E", 0x2252680, 0xf86, frame - 968) &&
               r.rdi == frame - 592 && r.rsi == bias + 0x2264030 + 628 * 48 && r.rdx == 48 &&
               memory.read(bias + 0x21f4590, original) == cpu::CopyResult::ok && read(static_address, original);
    }
    case Through::stream_allocate:
        return next("libc.prx", "xEszJVGpybs#D#E", 0x2252778, 0x1a14f, frame - 1064) &&
               r.rdi == frame - 976 && r.rsi == 32 && r.rdx == bias + 0x21f1df1 &&
               r.rcx == 4 && r.r8 == stream_size / 1024 && !(r.rax & 255) &&
               read(frame - 984, stream_offset);
    case Through::stream_label:
        return next("libkernel.prx", "NcaWUxfMNIQ#C#D", 0x2252780, 0x1a173, frame - 1064) &&
               r.rdi == frame - 992 && r.rsi == stream_size && r.rdx == 50 && !r.rcx &&
               r.r8 == stream_offset && r.r9 == 65536 && read(r.rsp + 8, frame - 976) &&
               read(r.rdi, uint64_t{});
    case Through::stream_map:
    case Through::stream_clear: {
        constexpr uint64_t address = services::DirectMemory::base + stream_offset;
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1bf50, frame - 1112) &&
               r.rdi == frame - 1048 && !r.rsi && r.rdx == 40 && read(bias + 0x2d77638, address) &&
               engine.gpu_readable(address, stream_size) &&
               read(frame - 1064, graphics + (through == Through::stream_map ? 4 : 20));
    }
    case Through::video_buffers:
        return next("libkernel.prx", "B+vc2AO2Zrc#C#D", 0x2252770, 0x1a105, frame - 1064) &&
               r.rdi == 2490368 && r.rsi == 65536 && r.rdx == 12 && r.rcx == frame - 984 &&
               read(frame - 780, uint32_t{}) && read(frame - 796, uint32_t{76800});
    case Through::video_attribute:
    case Through::video_entries: {
        constexpr auto first = services::DirectMemory::base + first_color_offset;
        constexpr std::array<uint64_t, 10> attributes{0, uint64_t{3840} << 32, 2160, 0, 0x8000000022000000ULL};
        if (!read(frame - 88, attributes)) return false;
        if (through == Through::video_attribute)
            return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1ad30, frame - 920) &&
                   r.rdi == frame - 160 && !r.rsi && r.rdx == 64;
        return next("libSceVideoOut.prx", "rKBUtgRrtbk#K#L", 0x2252910, 0x1add3, frame - 920) &&
               r.rdi == 1 && !r.rsi && !r.rdx && r.rcx == frame - 160 && r.r8 == 2 &&
               r.r9 == frame - 88 && read(r.rsp + 8, uint32_t{}) && read(r.rsp + 16, uint64_t{}) &&
               read(r.rcx, std::array<uint64_t, 8>{first, 0, 0, 0, first + surface_size});
    }
    case Through::surface_registration:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x2e604, frame - 2024) &&
               r.rdi == frame - 2000 && !r.rsi && r.rdx == 848 && read(frame - 748, uint32_t{1});
    case Through::second_surface: {
        constexpr auto first = services::DirectMemory::base + first_color_offset;
        for (unsigned i = 0; i != 2; ++i) {
            const auto address = first + i * surface_size;
            if (!engine.gpu_readable(address, surface_size) ||
                !read(graphics + 1336 + i * 128, uint32_t(address >> 8))) return false;
        }
        return next("libSceVideoOut.prx", "PjS5uASwcV8#K#L", 0x2252908, 0x1ad1d, frame - 920) &&
               read(frame - 748, uint32_t{2}) && r.rdi == frame - 88 &&
               r.rsi == 0x8000000022000000ULL && !r.rdx && r.rcx == 3840 && r.r8 == 2160 && !r.r9 &&
               read(r.rsp + 8, uint32_t{}) && read(r.rsp + 16, uint64_t{});
    }
    case Through::surface_size:
        return next("libkernel.prx", "B+vc2AO2Zrc#C#D", 0x2252770, 0x1a105, frame - 1064) &&
               r.rdi == surface_size && r.rsi == 65536 && r.rdx == 12 && r.rcx == frame - 984 &&
               read(frame - 496, surface_size);
    case Through::surface_allocate:
        return next("libc.prx", "xEszJVGpybs#D#E", 0x2252778, 0x1a14f, frame - 1064) &&
               r.rdi == frame - 976 && r.rsi == 32 && r.rdx == bias + 0x21f1df1 &&
               r.rcx == 2 && r.r8 == surface_size / 1024 && !(r.rax & 255) &&
               read(frame - 984, first_color_offset);
    case Through::surface_label:
        return next("libkernel.prx", "NcaWUxfMNIQ#C#D", 0x2252780, 0x1a173, frame - 1064) &&
               r.rdi == frame - 992 && r.rsi == surface_size && r.rdx == 50 && !r.rcx &&
               r.r8 == first_color_offset && r.r9 == 65536 && read(r.rsp + 8, frame - 976) &&
               read(r.rdi, uint64_t{});
    case Through::surface_map: {
        constexpr uint64_t address = services::DirectMemory::base + first_color_offset;
        return next("libSceAgcDriver.prx", "F0ZXt5q0ZTA#A#B", 0x2252a78, 0x30e14, frame - 1192) &&
               r.rdi == frame - 996 && read(frame - 760, address) && engine.gpu_readable(address, surface_size) &&
               read(graphics + 1336, uint32_t(address >> 8));
    }
    case Through::layout_clear:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x47fb3, frame - 2392) &&
               r.rdi == frame - 2000 && !r.rsi && r.rdx == 848 && read(r.rdi, std::array<uint8_t, 848>{});
    case Through::layout_reset:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x47fb3, frame - 2616) &&
               r.rdi == frame - 2024 && !r.rsi && r.rdx == 848 && read(frame - 720, uint32_t{});
    case Through::sync_limit:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x2e604, frame - 2024) &&
               r.rdi == frame - 2000 && !r.rsi && r.rdx == 848 &&
               read(frame - 464, std::array<uint32_t, 2>{3840, 2160}) &&
               read(frame - 748, uint32_t{});

    case Through::direct_allocate:
        return next("libc.prx", "xEszJVGpybs#D#E", 0x2252778, 0x1a14f, frame - 1064) &&
               r.rdi == frame - 976 && r.rsi == 32 && r.rdx == bias + 0x21f1df1 &&
               !r.rcx && r.r8 == 4096 && !(r.rax & 255) && read(frame - 984, uint64_t{});
    case Through::direct_label:
        return next("libkernel.prx", "NcaWUxfMNIQ#C#D", 0x2252780, 0x1a173, frame - 1064) &&
               r.rdi == frame - 992 && r.rsi == 4194304 && r.rdx == 50 && !r.rcx && !r.r8 &&
               r.r9 == 65536 && read(r.rsp + 8, frame - 976) && read(r.rdi, uint64_t{});
    case Through::direct_map:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1b416, frame - 1192) &&
               r.rdi == frame - 1032 && !r.rsi && r.rdx == 96 &&
               read(frame - 736, services::DirectMemory::base) &&
               engine.gpu_readable(services::DirectMemory::base, 4194304);
    case Through::registration_query:
        return next("libkernel.prx", "B+vc2AO2Zrc#C#D", 0x2252770, 0x1a105, frame - 1064) &&
               r.rdi == 4194304 && r.rsi == 65536 && r.rdx == 12 && r.rcx == frame - 984 &&
               read(frame - 720, services::registration_unavailable) && read(frame - 368, uint64_t{});
    case Through::agc_defaults:
        return next("libSceAgc.prx", "wRbq6ZjNop4#B#C", 0x2252cb8, 0x21d09, frame - 968) &&
               r.rdi == 13 && !r.rax;
    case Through::agc_internal:
        return next("libSceAgc.prx", "BfBDZGbti7A#B#C", 0x2253028, 0x21cb4, frame - 952) &&
               r.rdi == bias + 0x2d7773c && !r.rax;
    case Through::agc_trinity:
        return next("libSceAgcDriver.prx", "AOLcoIkQDgM#A#B", 0x2252ae0, 0x1aa22, frame - 920) &&
               r.rdi == frame - 368 && r.rsi == 128 && r.rdx == 64 &&
               read(bias + 0x2d77738, uint32_t{2}) && read(bias + 0x2d7773c, uint8_t{});
    case Through::agc_init:
        return next("libSceAgc.prx", "2JtWUUiYBXs#B#C", 0x2252c40, 0x1e869, frame - 968) &&
               !r.rax && r.rdi == 13 && read(bias + 0x2d77734, std::array<uint32_t, 8>{0, 1});
    case Through::graphics_zero:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1a9d2, frame - 920) &&
               r.rdi == graphics + 1592 && !r.rsi && r.rdx == 128;
    case Through::graphics_reset:
        return next("libkernel.prx", "vSMAm3cxYTY#C#D", 0x22531a8, 0x21c41, frame - 952) &&
               r.rdi == bias + 0x2254000 && r.rsi == 0x4c40 && r.rdx == 18;
    case Through::protect_write:
        return next("libkernel.prx", "vSMAm3cxYTY#C#D", 0x22531a8, 0x21c6b, frame - 952) &&
               r.rdi == bias + 0x225c000 && r.rsi == 0x69b0 && r.rdx == 17;
    case Through::protect_read:
        return next("libSceAgc.prx", "23LRUSvYu1M#B#C", 0x2252c10, 0x21c82, frame - 952) &&
               r.rdi == bias + 0x2d77734 && r.rsi == 13 &&
               read(r.rdi, std::array<uint32_t, 8>{0, 1});

    case Through::uds_module:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x15f66, frame - 72) &&
               r.rdi == frame - 24 && !r.rsi && r.rdx == 16;
    case Through::uds_zero:
        return next(uds, "sjaobBgqeB4#F#G", 0x2252700, 0x15f7f, frame - 72) &&
               r.rdi == frame - 24 && read(r.rdi, std::array<uint64_t, 2>{16, 16384});
    case Through::uds_initialize:
        return next("libSceUserService.prx", "CdWp0oHWGr0#E#F", 0x2252708, 0x15f88, frame - 72) &&
               r.rdi == frame - 28 && !r.rax;
    case Through::uds_user:
        return next(uds, "5zBnau1uIEo#F#G", 0x2252710, 0x15fc5, frame - 72) &&
               r.rdi == bias + 0x2271ce4 && r.rsi == 1 && !r.rdx && !r.rcx && read(r.rdi, UINT32_MAX);
    case Through::uds_context:
        return next(uds, "hT0IAEvN+M0#F#G", 0x2252718, 0x15fed, frame - 72) &&
               r.rdi == bias + 0x2271ce0 && read(r.rdi, UINT32_MAX);
    case Through::uds_handle:
        return next(uds, "tpFJ8LIKvPw#F#G", 0x2252720, 0x16014, frame - 72) &&
               r.rdi == 1 && r.rsi == 1 && !r.rdx;
    case Through::uds_register:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1a9b8, frame - 920) &&
               r.rdi == bias + 0x2d74320 + 1720 && !r.rsi && r.rdx == 128;

    case Through::dialog_module:
        return next("libSceUserService.prx", "CdWp0oHWGr0#E#F", 0x2252708, 0x1dd0a, frame - 232) &&
               r.rdi == save + 32;
    case Through::save_user:
        return next("libSceSaveData.native.prx", "TywrFKCoLGY#N#O", 0x2252930, 0x1dd2b, frame - 232) && !r.rdi;
    case Through::save_data:
        return next("libSceCommonDialog.prx", "uoUpLGNkygk#O#P", 0x2252938, 0x1dd48, frame - 232) && !r.rax;
    case Through::common_dialog:
        return next("libSceSaveDataDialog.native.prx", "s9e3+YpRnzw#P#Q", 0x2252940, 0x1dd65, frame - 232) && !r.rax;
    case Through::save_dialog:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1de7e, frame - 584) &&
               r.rdi == save + 40 && !r.rsi && r.rdx == 80;
    case Through::save_mount:
        return next("libc.prx", "eLdDw6l0-bU#D#E", 0x2252920, 0x1dc88, frame - 264) &&
               r.rdi == frame - 80 && r.rsi == 64 && r.rdx == bias + 0x21f12d7 &&
               r.rcx == save + 120 && !(r.rax & 255) && r.r8 &&
               read(bias + 0x226eb88, r.r8) && read(save + 120, std::array<uint8_t, 16>{});
    case Through::format:
        return next("libkernel.prx", "eV9wAD2riIA#C#D", 0x2252948, 0x1ddaa, frame - 232) &&
               r.rdi == frame - 80 && r.rsi == frame - 200 && r.rax && r.rax < 64 && read(r.rdi + r.rax, uint8_t{});
    case Through::save_stat:
        return next("libSceSaveData.native.prx", "uW4vfTwMQVo#N#O", 0x2252960, 0x1e02a, frame - 264) &&
               !r.rdi && r.rsi == save + 120 && read(frame - 208, services::kernel_enoent);
    case Through::save_unmount:
        return next("libSceSysmodule.prx", "g8cM39EUZ6o#I#J", 0x22526f8, 0x15f48, frame - 72) &&
               r.rdi == 261 && read(save + 184, uint8_t{});
    case Through::mount_zero:
        return next("libSceSaveData.native.prx", "ZP4e7rlzOUk#N#O", 0x2252950, 0x1dedd, frame - 584) &&
               r.rdi == save + 40 && r.rsi == save + 120 &&
               read(r.rdi, std::array<uint64_t, 10>{1, save, 48, 0, 1, 0xffffffff});

    case Through::attr_init:
        return next("libkernel.prx", "UTXzJbWhhTE#C#D", 0x22527e8, 0x1710f, sp) &&
               r.rdi == attr && r.rsi == 262144;
    case Through::attr_stack:
        return next("libkernel.prx", "6UgtwV+0zb4#C#D", 0x22527f0, 0x1713b, sp) &&
               r.rdi == bias + 0x22724f8 && r.rsi == attr && r.rdx == bias + 0x16640 &&
               !r.rcx && r.r8 == bias + 0x21f1de2;
    case Through::thread_create:
        return next("libkernel.prx", "62KCwEMmzcM#C#D", 0x22527f8, 0x1714d, sp) &&
               r.rdi == attr && read(frame - 708, services::thread_eagain);
    case Through::attr_destroy:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x17160, sp) &&
               r.rdi == frame + 400 && !r.rsi && r.rdx == 112;
    case Through::audio_zero:
        return next("libc.prx", "Q3VBxCXhUHs#D#E", 0x2252680, 0x11c4, frame + 8) &&
               r.rdi == bias + 0x2272590 && r.rsi == frame + 400 && r.rdx == 112;
    case Through::audio_copy:
        return next("libc.prx", "8zTFvBIAIN8#D#E", 0x22526a0, 0x1dcca, frame - 232) &&
               r.rdi == bias + 0x2d77670 && !r.rsi && r.rdx == 32;
    case Through::save_zero:
        return next("libc.prx", "SfQIZcqvvms#D#E", 0x2252928, 0x1dce2, frame - 232) &&
               r.rdi == bias + 0x2d77670 && r.rsi == bias + 0x21f0e46 && r.rdx == 32 &&
               read(r.rdi, std::array<uint8_t, 32>{});
    case Through::save_name: {
        std::array<uint8_t, 32> name{};
        if (memory.read(bias + 0x21f0e46, name) != cpu::CopyResult::ok || r.rax >= name.size() ||
            std::ranges::find(name, 0) != name.begin() + r.rax) return false;
        std::fill(name.begin() + r.rax, name.end(), 0);
        return read(bias + 0x2d77670, name) &&
               next("libSceSysmodule.prx", "g8cM39EUZ6o#I#J", 0x22526f8, 0x1dcec, frame - 232) && r.rdi == 160;
    }
    default: return false;
    }
}
}
