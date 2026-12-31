#pragma once
#include "modes.hpp"
#include "runtime/scoped_reservations.hpp"
#include "runtime/agc_submit.hpp"
#include "runtime/agc_flip.hpp"
#include "runtime/agc_event.hpp"
#include "runtime/agc_draw_auto.hpp"
#include "runtime/agc_compute.hpp"
#include "runtime/agc_acquire.hpp"
#include "runtime/agc_scratch.hpp"
#include "runtime/agc_wait_safe.hpp"
#include "runtime/agc_patch.hpp"
#include "runtime/agc_indirect.hpp"
#include "runtime/agc_prim.hpp"
#include "runtime/agc_direct.hpp"
#include "runtime/agc_payload.hpp"
#include "runtime/agc_interpolant.hpp"
#include "ps5/loader.hpp"
#include "services/game_intent.hpp"
#include "services/video_out.hpp"
#include "services/video_attribute.hpp"
#include "services/video_buffers.hpp"
#include "services/user_service.hpp"
#include "services/pad.hpp"
#include "services/memory.hpp"
#include "services/sysmodule.hpp"
#include "services/ngs2.hpp"
#include "services/heap.hpp"
#include "services/threads.hpp"
#include "services/dialogs.hpp"
#include "services/uds.hpp"
#include "services/agc.hpp"
#include "services/shader.hpp"
#include "services/counter.hpp"
#include "services/system_status.hpp"
#include "services/constructors.hpp"
#include "services/scalar_math.hpp"
#include "services/static_guard.hpp"
#include "services/random.hpp"
#include "services/thread_pad.hpp"
#include "services/defaults.hpp"
#include "services/registration.hpp"
#include "services/driver_state.hpp"
#include "services/direct_memory.hpp"
#include "services/label.hpp"
#include "services/protection.hpp"
#include "services/mount.hpp"
#include "services/save_stat.hpp"
#include "services/progression.hpp"
#include "services/libc_binding.hpp"
#include "services/format.hpp"
#include "services/strings.hpp"
#include "services/compare.hpp"

namespace ps5::runtime::live_profile {
inline constexpr uint64_t exit_trap = traps + 16;

// No guest library initialization or TLS. Registration state belongs to Session.
inline constexpr std::array constructor_nids{"1D0H2KNjshE", "8zTFvBIAIN8", "tsvEmnenz48", "YaHc3GS7y7g"};
inline constexpr uint64_t service_base = traps + 32;
inline constexpr uint64_t intent_trap = service_base + 2 * constructor_nids.size();
inline constexpr uint64_t video_trap = intent_trap + 2;
inline constexpr uint64_t user_trap = video_trap + 2;
inline constexpr auto srand_trap = user_trap + 242 + 2 * services::float_math_imports.size();
inline constexpr uint64_t swprintf_trap = srand_trap + 2;
inline constexpr uint64_t wcscpy_trap = swprintf_trap + 2;
using services::progression_base;
static_assert(wcscpy_trap + 2 <= progression_base);
static_assert(progression_base + 2 * services::progression_imports.size() <= callbacks);
inline constexpr uint64_t pad_reset_light_bar_trap = user_trap + 228;
inline constexpr uint64_t ngs2_voice_state_flags_trap = user_trap + 230;
inline constexpr std::array headless_audio_imports{
    std::pair{services::ngs2_voice_query_nid, user_trap + 232},
    std::pair{services::ngs2_pan_init_nid, user_trap + 234},
    std::pair{services::ngs2_pan_matrix_nid, user_trap + 236},
    std::pair{services::ngs2_system_render_nid, user_trap + 238},
};

// Only for the existing 0x209, module 257/library 1 dependencies below.
// Unlisted functions stay on the deferred diagnostic path.
struct Adapter {
    Through since;
    std::string_view module, nid;
    uint64_t trap;
    bool (*matches)(const loader::Binding&, uint64_t);
};
// The original malloc trap directly precedes the free trap. A callable
// profile needs a dedicated INT3/RET pair shared by both malloc references.
inline constexpr uint64_t free_trap = user_trap + 108;
inline constexpr uint64_t allocation_trap = user_trap + 16;
inline constexpr std::array base_adapters{
    Adapter{Through::user_service, "libSceUserService", services::user_service_initialize_nid,
            user_trap, services::user_service_binding},
    Adapter{Through::pad_init, "libScePad", services::pad_init_nid,
            user_trap + 2, services::pad_init_binding},
    Adapter{Through::initial_user, "libSceUserService", services::initial_user_nid,
            user_trap + 4, services::initial_user_binding},
    Adapter{Through::pad_open, "libScePad", services::pad_open_nid,
            user_trap + 6, services::pad_open_binding},
    Adapter{Through::pad_info, "libScePad", services::pad_controller_information_nid,
            user_trap + 8, services::pad_controller_information_binding},
    Adapter{Through::copy, "libc", services::memcpy_nid, user_trap + 10, services::memcpy_binding},
    Adapter{Through::sysmodule, "libSceSysmodule", services::sysmodule_load_nid,
            user_trap + 12, services::sysmodule_load_binding},
    Adapter{Through::ngs2_query, "libSceNgs2", services::ngs2_query_nid,
            user_trap + 14, services::ngs2_query_binding},
    Adapter{Through::allocate, "libc", services::malloc_nid, allocation_trap, services::malloc_binding},
    Adapter{Through::ngs2_create, "libSceNgs2", services::ngs2_create_nid,
            user_trap + 18, services::ngs2_create_binding},
    Adapter{Through::sampler_query, "libSceNgs2", services::ngs2_rack_query_nid,
            user_trap + 20, services::ngs2_rack_query_binding},
    Adapter{Through::sampler_create, "libSceNgs2", services::ngs2_rack_create_nid,
            user_trap + 22, services::ngs2_rack_create_binding},
    Adapter{Through::rack_info, "libSceNgs2", services::ngs2_rack_info_nid,
            user_trap + 24, services::ngs2_rack_info_binding},
    Adapter{Through::voice, "libSceNgs2", services::ngs2_voice_handle_nid,
            user_trap + 26, services::ngs2_voice_handle_binding},
    Adapter{Through::control, "libSceNgs2", services::ngs2_voice_control_nid,
            user_trap + 28, services::ngs2_voice_control_binding},
    Adapter{Through::voice_run, "libSceNgs2", services::ngs2_voice_run_nid,
            user_trap + 30, services::ngs2_voice_run_binding},
    Adapter{Through::attr_init, "libkernel", services::thread_attr_init_nid,
            user_trap + 32, services::thread_attr_init_binding},
    Adapter{Through::attr_stack, "libkernel", services::thread_attr_stack_nid,
            user_trap + 34, services::thread_attr_stack_binding},
    Adapter{Through::thread_create, "libkernel", services::thread_create_nid,
            user_trap + 36, services::thread_create_binding},
    Adapter{Through::attr_destroy, "libkernel", services::thread_attr_destroy_nid,
            user_trap + 38, services::thread_attr_destroy_binding},
    Adapter{Through::save_name, "libc", services::strlcpy_nid,
            user_trap + 40, services::strlcpy_binding},
    Adapter{Through::save_data, "libSceSaveData.native", services::save_data_initialize_nid,
            user_trap + 42, services::save_data_initialize_binding},
    Adapter{Through::common_dialog, "libSceCommonDialog", services::common_dialog_initialize_nid,
            user_trap + 44, services::common_dialog_initialize_binding},
    Adapter{Through::save_dialog, "libSceSaveDataDialog.native", services::save_dialog_initialize_nid,
            user_trap + 46, services::save_dialog_initialize_binding},
    Adapter{Through::save_mount, "libSceSaveData.native", services::save_mount_nid,
            user_trap + 48, services::save_mount_binding},
    Adapter{Through::format, "libc", services::snprintf_nid,
            user_trap + 50, services::snprintf_binding},
    Adapter{Through::save_stat, "libkernel", services::kernel_stat_nid,
            user_trap + 52, services::kernel_stat_binding},
    Adapter{Through::save_unmount, "libSceSaveData.native", services::save_unmount_nid,
            user_trap + 54, services::save_unmount_binding},
    Adapter{Through::uds_initialize, "libSceNpUniversalDataSystem", services::uds_initialize_nid,
            user_trap + 56, services::uds_initialize_binding},
    Adapter{Through::uds_context, "libSceNpUniversalDataSystem", services::uds_create_context_nid,
            user_trap + 58, services::uds_create_context_binding},
    Adapter{Through::uds_handle, "libSceNpUniversalDataSystem", services::uds_create_handle_nid,
            user_trap + 60, services::uds_create_handle_binding},
    Adapter{Through::uds_register, "libSceNpUniversalDataSystem", services::uds_register_context_nid,
            user_trap + 62, services::uds_register_context_binding},
    Adapter{Through::protect_write, "libkernel", services::mprotect_nid,
            user_trap + 64, services::mprotect_binding},
    Adapter{Through::agc_init, "libSceAgc", services::agc_init_nid,
            user_trap + 66, services::agc_init_binding},
    Adapter{Through::agc_defaults, "libSceAgc", services::agc_defaults_nid,
            user_trap + 68, services::agc_defaults_binding},
    Adapter{Through::agc_internal, "libSceAgc", services::agc_internal_nid,
            user_trap + 70, services::agc_internal_binding},
    Adapter{Through::agc_trinity, "libSceAgc", services::agc_trinity_nid,
            user_trap + 72, services::agc_trinity_binding},
    Adapter{Through::registration_query, "libSceAgcDriver", services::registration_query_nid,
            user_trap + 74, services::registration_query_binding},
    Adapter{Through::direct_allocate, "libkernel", services::direct_allocate_nid,
            user_trap + 76, services::direct_allocate_binding},
    Adapter{Through::direct_label, "libc", services::sprintf_s_nid,
            user_trap + 78, services::sprintf_s_binding},
    Adapter{Through::direct_map, "libkernel", services::direct_map_nid,
            user_trap + 80, services::direct_map_binding},
    Adapter{Through::default_owner, "libSceAgcDriver", services::default_owner_nid,
            user_trap + 82, services::default_owner_binding},
    Adapter{Through::max_name_length, "libSceAgcDriver", services::max_name_length_nid,
            user_trap + 84, services::max_name_length_binding},
    Adapter{Through::video_attribute, "libSceVideoOut", services::video_attribute_nid,
            user_trap + 86, services::video_attribute_binding},
    Adapter{Through::video_buffers, "libSceVideoOut", services::video_buffers_nid,
            user_trap + 88, services::video_buffers_binding},
    Adapter{Through::first_name, "libc", services::strcmp_nid,
            user_trap + 90, services::strcmp_binding},
    Adapter{Through::shader, "libSceAgc", services::shader_nid,
            user_trap + 92, services::shader_binding},
    Adapter{Through::counter_frequency, "libkernel", services::counter_frequency_nid,
            user_trap + 94, services::counter_frequency_binding},
    Adapter{Through::system_status, "libSceSystemService", services::system_status_nid,
            user_trap + 96, services::system_status_binding},
    Adapter{Through::operator_new, "libc", services::operator_new_nid,
            user_trap + 98, services::operator_new_binding},
    Adapter{Through::thread_pad_construct, "libc", services::thread_pad_construct_nid,
            user_trap + 100, services::thread_pad_construct_binding},
    Adapter{Through::thread_pad_launch, "libc", services::thread_pad_launch_nid,
            user_trap + 102, services::thread_pad_launch_binding},
    Adapter{Through::thread_pad_release, "libc", services::thread_pad_release_nid,
            user_trap + 104, services::thread_pad_release_binding},
    Adapter{Through::thread_pad_destroy, "libc", services::thread_pad_destroy_nid,
            user_trap + 106, services::thread_pad_destroy_binding},
    Adapter{Through::reader_free, "libc", services::free_nid,
            free_trap, services::free_binding},
    Adapter{Through::image_data, "libc", services::realloc_nid,
            user_trap + 110, services::realloc_binding},
    Adapter{Through::launch, "libSceSystemService", services::system_param_nid,
            user_trap + 112, services::system_param_binding},
    Adapter{Through::launch, "libc", services::mutex_lock_nid,
            user_trap + 114, services::mutex_lock_binding},
    Adapter{Through::launch, "libc", services::mutex_unlock_nid,
            user_trap + 116, services::mutex_unlock_binding},
    Adapter{Through::launch, "libc", services::fmodf_nid,
            user_trap + 118, services::fmodf_binding},
    Adapter{Through::launch, "libc", services::thread_id_nid,
            user_trap + 120, services::thread_id_binding},
    Adapter{Through::launch, "libc", services::thread_join_nid,
            user_trap + 122, services::thread_join_binding},
    Adapter{Through::launch, "libc", services::memcmp_nid,
            user_trap + 124, services::memcmp_binding},
    Adapter{Through::launch, "libc", services::qsort_nid,
            user_trap + 126, services::qsort_binding},
    Adapter{Through::launch, "libSceAgcDriver", submit_dcb_nid,
            user_trap + 148, submit_dcb_binding},
    Adapter{Through::launch, "libc", services::ldexp_nid,
            user_trap + 128, services::ldexp_binding},
    Adapter{Through::launch, "libc", services::log_nid,
            user_trap + 130, services::log_binding},
    Adapter{Through::launch, "libc", services::exp_nid,
            user_trap + 132, services::exp_binding},
    Adapter{Through::launch, "libc", services::pow_nid,
            user_trap + 134, services::pow_binding},
    Adapter{Through::launch, "libc", services::cos_nid,
            user_trap + 136, services::cos_binding},
    Adapter{Through::launch, "libc", services::sin_nid,
            user_trap + 138, services::sin_binding},
    Adapter{Through::launch, "libc", services::operator_delete_nid,
            user_trap + 140, services::operator_delete_binding},
    Adapter{Through::launch, "libScePad", services::pad_set_light_bar_nid,
            user_trap + 142, services::pad_set_light_bar_binding},
    Adapter{Through::launch, "libSceSystemService", services::hide_splash_nid,
            user_trap + 144, services::hide_splash_binding},
    Adapter{Through::launch, "libkernel", services::counter_nid,
            user_trap + 146, services::counter_binding},
    Adapter{Through::launch, "libScePad", services::pad_read_nid,
            user_trap + 150, services::pad_read_binding},
    Adapter{Through::launch, "libSceSaveDataDialog.native", services::save_dialog_update_nid,
            user_trap + 152, services::save_dialog_update_binding},
    Adapter{Through::launch, "libSceAgc", reset_queue_nid, user_trap + 154, reset_queue_binding},
    Adapter{Through::launch, "libSceAgc", set_flip_nid, user_trap + 156, set_flip_binding},
    Adapter{Through::launch, "libSceAgc", cx_indirect_nid, user_trap + 158, cx_indirect_binding},
    Adapter{Through::launch, "libSceAgc", cx_address_nid, user_trap + 160, cx_address_binding},
    Adapter{Through::launch, "libSceAgc", cx_add_nid, user_trap + 162, cx_add_binding},
    Adapter{Through::launch, "libSceAgc", sh_indirect_nid, user_trap + 164, sh_indirect_binding},
    Adapter{Through::launch, "libSceAgc", sh_address_nid, user_trap + 166, sh_address_binding},
    Adapter{Through::launch, "libSceAgc", sh_add_nid, user_trap + 168, sh_add_binding},
    Adapter{Through::launch, "libSceAgc", prim_nid, user_trap + 170, prim_binding},
    Adapter{Through::launch, "libSceAgc", uc_indirect_nid, user_trap + 172, uc_indirect_binding},
    Adapter{Through::launch, "libSceAgc", uc_address_nid, user_trap + 174, uc_address_binding},
    Adapter{Through::launch, "libSceAgc", uc_add_nid, user_trap + 176, uc_add_binding},
    Adapter{Through::launch, "libSceAgc", interpolant_nid, user_trap + 178, interpolant_binding},
    Adapter{Through::launch, "libSceAgc", sh_direct_nid, user_trap + 180, sh_direct_binding},
    Adapter{Through::launch, "libSceAgc", payload_nid, user_trap + 182, payload_binding},
    Adapter{Through::launch, "libc", services::guard_acquire_nid, user_trap + 184, services::guard_acquire_binding},
    Adapter{Through::launch, "libc", services::guard_release_nid, user_trap + 186, services::guard_release_binding},
    Adapter{Through::launch, "libc", services::rand_nid, user_trap + 188, services::rand_binding},
    Adapter{Through::launch, "libc", services::sinf_nid, user_trap + 190, services::sinf_binding},
    Adapter{Through::launch, "libc", services::cosf_nid, user_trap + 192, services::cosf_binding},
    Adapter{Through::launch, "libSceNgs2", services::ngs2_voice_get_port_info_nid, user_trap + 194, services::ngs2_voice_get_port_info_binding},
    Adapter{Through::launch, "libScePad", services::pad_set_vibration_nid, user_trap + 196, services::pad_set_vibration_binding},
    Adapter{Through::launch, "libSceAgc", event_write_nid, user_trap + 198, event_write_binding},
    Adapter{Through::launch, "libSceAgc", scratch_nop_nid, user_trap + 200, scratch_nop_binding},
    Adapter{Through::launch, "libSceAgc", scratch_write_nid, user_trap + 202, scratch_write_binding},
    Adapter{Through::launch, "libSceAgc", scratch_release_nid, user_trap + 204, scratch_release_binding},
    Adapter{Through::launch, "libSceAgc", scratch_wait_nid, user_trap + 206, scratch_wait_binding},
    Adapter{Through::launch, "libSceAgc", patch_write_nid, user_trap + 208, patch_write_binding},
    Adapter{Through::launch, "libSceAgc", patch_wait_nid, user_trap + 210, patch_wait_binding},
    Adapter{Through::launch, "libSceAgc", patch_release_nid, user_trap + 212, patch_release_binding},
    Adapter{Through::launch, "libSceAgc", acquire_nid, user_trap + 214, acquire_binding},
    Adapter{Through::launch, "libSceAgcDriver", services::register_owner_nid, user_trap + 216, services::register_owner_binding},
    Adapter{Through::launch, "libSceAgc", compute_list_nid, user_trap + 218, compute_list_binding},
    Adapter{Through::launch, "libSceAgc", compute_dispatch_nid, user_trap + 220, compute_dispatch_binding},
    Adapter{Through::launch, "libSceAgc", draw_auto_nid, user_trap + 222, draw_auto_binding},
    Adapter{Through::launch, "libSceAgc", wait_safe_nid, user_trap + 224, wait_safe_binding},
    Adapter{Through::launch, "libc", services::srand_nid, srand_trap, services::srand_binding},
    Adapter{Through::launch, "libc", services::remainderf_nid, user_trap + 240, services::remainderf_binding},
};
inline constexpr auto adapters = [] {
    std::array<Adapter, base_adapters.size() + services::float_math_imports.size()> result{};
    for (size_t i = 0; i < base_adapters.size(); ++i) result[i] = base_adapters[i];
    for (size_t i = 0; i < services::float_math_imports.size(); ++i) {
        const auto& import = services::float_math_imports[i];
        result[base_adapters.size() + i] = {Through::launch, "libc", import.nid, user_trap + 242 + 2 * i,
                                          import.matches};
    }
    return result;
}();
constexpr bool valid_registry(std::span<const Adapter> entries) {
    for (const auto& a : entries) {
        if (!a.matches || a.nid.size() != 11 || a.module.empty() ||
            a.trap < user_trap || a.trap >= callbacks - 1) return false;
        for (const auto& b : entries) {
            if (&a == &b) continue;
            if ((a.since == b.since && a.since != Through::launch) ||
                (a.since == b.since && a.nid == b.nid) || (a.module == b.module && a.nid == b.nid) ||
                (a.trap <= b.trap + 1 && b.trap <= a.trap + 1)) return false;
        }
    }
    return true;
}
static_assert(valid_registry(adapters));

// Use the primary catalog's exact slot and dependency for scoped calls.
// Adapter::matches remains the staged launcher's uppercase PLT check.
template<const auto& Nid>
inline bool scoped_primary_binding(const loader::Binding& b, uint64_t pc) {
    static_assert(std::ranges::count(adapters, Nid, &Adapter::nid) == 1);
    constexpr auto entry = std::ranges::find(adapters, Nid, &Adapter::nid);
    if (pc != entry->trap || !b.target || !b.required.module) return false;
    const std::string_view dependency = *b.required.module;
    return dependency.starts_with(entry->module) && dependency.substr(entry->module.size()) == ".prx" &&
           services::resolved_function_binding(b, pc, dependency, Nid);
}

// Run once after the mode-specific native and stateful providers. Preserve
// trap addresses even when a higher-priority provider owns an import.
inline void offer_progression(loader::LinkOptions& options, bool scoped = false) {
    using Tier = services::ProgressionTier;
    for (auto tier : {Tier::local, Tier::adapted, Tier::offline}) {
        for (size_t i = 0; i < services::progression_imports.size(); ++i) {
            const auto& entry = services::progression_imports[i];
            if (entry.tier() != tier || (scoped && entry.interactive_only())) continue;
            for (auto& dep : options.native_dependencies) {
                if (dep.dependency != entry.module || dep.startup != loader::NativeStartup::stateless ||
                    dep.abi != 0x209 || dep.module_bits != 0x101 || dep.library_bits != 1 ||
                    !(entry.module == "libSceSaveData.native.prx"
                        ? dep.module == "libSceSaveData_native" && dep.library == dep.module
                        : entry.module == "libSceSaveDataDialog.native.prx"
                        ? dep.module == "libSceSaveDataDialog" && dep.library == "libSceSaveDataDialog.native"
                        : dep.module == dep.library && dep.module + ".prx" == dep.dependency) ||
                    std::ranges::any_of(dep.exports, [&](const auto& e) { return e.nid == entry.nid; }))
                    continue;
                dep.exports.push_back({std::string(entry.nid), loader::SymbolKind::function, progression_base + 2 * i});
            }
        }
    }
}

// Scoped dispatch has already qualified the catalog and checked the live
// slot. Unlike the staged launcher it admits eager references and the full
// importer-local alphabet. Only additional providers enter this dispatch.
inline std::optional<size_t> scoped_additional_index(const loader::Binding& b, uint64_t pc) {
    if (!b.target || pc < progression_base || (pc & 1)) return {};
    const auto index = (pc - progression_base) / 2;
    if (index >= services::progression_imports.size()) return {};
    const auto& entry = services::progression_imports[index];
    if (entry.group == services::ProviderGroup::basic || entry.interactive_only() ||
        !services::resolved_function_binding(b, pc, entry.module, entry.nid)) return {};
    return index;
}

inline void offer_primary(loader::LinkOptions& options, Through through, bool dynamic_agc,
                          bool progression, bool headless_audio) {
    using namespace loader;
    auto add = [&](std::string name, std::string module, std::string library,
                   std::vector<NativeExport> exports = {}) {
        for (const auto& entry : adapters)
            if (through >= entry.since && entry.module == name &&
                (dynamic_agc || (entry.nid != wait_safe_nid && entry.nid != services::srand_nid)))
                exports.push_back({std::string(entry.nid), SymbolKind::function, entry.trap});
        if (progression && dynamic_agc && through == Through::launch && name == "libc") {
            exports.push_back({services::swprintf_nid, SymbolKind::function, swprintf_trap});
            exports.push_back({services::wcscpy_nid, SymbolKind::function, wcscpy_trap});
        }
        if (progression && through == Through::launch && name == "libSceAgc")
            exports.push_back({agc_suspend_point_nid, SymbolKind::function, user_trap + 226});
        if (progression && through == Through::launch && name == "libScePad")
            exports.push_back({services::pad_reset_light_bar_nid, SymbolKind::function, pad_reset_light_bar_trap});
        if (progression && headless_audio && through == Through::launch && name == "libSceNgs2") {
            exports.push_back({services::ngs2_voice_get_state_flags_nid, SymbolKind::function, ngs2_voice_state_flags_trap});
            for (const auto& [nid, trap] : headless_audio_imports)
                exports.push_back({nid, SymbolKind::function, trap});
        }
        options.native_dependencies.push_back({name + ".prx", module, library,
            0x101, 1, 0x209, NativeStartup::stateless, std::move(exports)});
    };
    for (auto name : {"libSceAgcDriver", "libSceAgc", "libSceUserService",
                      "libSceNpUniversalDataSystem", "libSceNgs2", "libSceAudioOut",
                      "libSceSysmodule", "libSceSystemService", "libSceVideoOut",
                      "libSceNpGameIntent", "libScePad", "libSceCommonDialog", "libSceRtc"}) {
        add(name, name, name);
        if (through >= Through::video_out && std::string_view(name) == "libSceVideoOut")
            options.native_dependencies.back().exports.push_back(
                {services::video_out_open_nid, SymbolKind::function, video_trap});
        if (through >= Through::game_intent && std::string_view(name) == "libSceNpGameIntent")
            options.native_dependencies.back().exports.push_back(
                {services::game_intent_nid, SymbolKind::function, intent_trap});
    }
    add("libSceSaveData.native", "libSceSaveData_native", "libSceSaveData_native");
    add("libSceSaveDataDialog.native", "libSceSaveDataDialog", "libSceSaveDataDialog.native");
    add("libkernel", "libkernel", "libkernel", {{"f7uOxY9mM1U", SymbolKind::data, guard}});
    add("libc", "libc", "libc", {{"P330P3dFF68", SymbolKind::data, object},
                                {"bzQExy189ZI", SymbolKind::function, first}});
    if (through < Through::reader_free)
        options.native_dependencies.back().exports.push_back(
            {services::free_nid, SymbolKind::function, traps + 2});
    if (through < Through::allocate)
        options.native_dependencies.back().exports.push_back(
            {services::malloc_nid, SymbolKind::function, traps + 1});
    if (through >= Through::callbacks)
        options.native_dependencies.back().exports.push_back(
            {"8G2LB+A3rzg", SymbolKind::function, exit_trap});
    if (through >= Through::constructors)
        for (size_t i = 0; i < constructor_nids.size(); ++i)
            options.native_dependencies.back().exports.push_back(
                {constructor_nids[i], SymbolKind::function, service_base + 2 * i});
}
}
