#pragma once

#include "runtime/kernel_wait.hpp"
#include "services/scoped_exception.hpp"
#include "runtime/tls_resolver.hpp"
#include "scoped_fallback.hpp"
#include "scoped_extensions.hpp"
#include "scoped_backtrace.hpp"
#include "scoped_batches.hpp"
#include "scoped_video.hpp"
#include "scoped_schedule.hpp"
#include "services/scoped_event_flag.hpp"
#include "offline_dependencies.hpp"
#include "services/scoped_app_content.hpp"
#include "services/scoped_playgo.hpp"
#include "services/ampr_markers.hpp"
#include "services/ampr_sync.hpp"
#include "services/ampr_gather.hpp"
#include "services/scoped_uds_properties.hpp"
#include "services/scoped_peripherals.hpp"
#include "services/scoped_system.hpp"
#include "services/scoped_libc_extra.hpp"
#include "services/scoped_guest_dialogs.hpp"
#include "services/scoped_av.hpp"
#include "services/scoped_audio.hpp"
#include "services/scoped_ajm.hpp"
#include "services/scoped_dialogs.hpp"
#include "services/callback_nids.hpp"
#include "services/scoped_cxx.hpp"
#include "services/scoped_cxx_lifetime.hpp"
#include "services/scoped_kernel_core.hpp"
#include "services/scoped_libc_core.hpp"
#include "services/scoped_posix_io.hpp"
#include "services/scoped_memory.hpp"
#include "services/scoped_vm.hpp"
#include "services/scoped_batch.hpp"
#include "services/scoped_printf.hpp"
#include "services/scoped_vsnprintf.hpp"
#include "services/scoped_wide.hpp"
#include "services/scoped_direct.hpp"
#include "services/scoped_map.hpp"
#include "services/scoped_posix.hpp"
#include "services/scoped_user.hpp"
#include "services/scoped_web.hpp"
#include "services/scoped_offline.hpp"
#include "services/scoped_np.hpp"
#include "services/scoped_pad.hpp"
#include "services/scoped_json.hpp"
#include "services/scoped_np_manager.hpp"
#include "services/scoped_game_update.hpp"
#include "services/scoped_modules.hpp"
#include "services/scoped_optional.hpp"
#include "services/scoped_trophy.hpp"
#include "services/scoped_process.hpp"
#include "services/native_libc.hpp"
#include "services/native_objects.hpp"
#include "services/native_web.hpp"
#include "services/scalar_math.hpp"

namespace ps5::runtime::live_profile {
using runtime::scoped_usleep_nid;
using runtime::scoped_posix_usleep_nid;
inline constexpr std::string_view scoped_query_nid = "rVjRvHJ0X6c";
inline constexpr uint64_t scoped_services = traps + 2 * page;
inline constexpr uint64_t scoped_divide_trap = scoped_services + 0x140;
inline constexpr uint64_t scoped_tls_trap = scoped_services + 0x342;
inline constexpr uint64_t raise_exception_trap = scoped_services + 0x374;
inline constexpr uint64_t install_exception_trap = scoped_services + 0x372;
inline constexpr uint64_t kernel_posix_clock_trap = scoped_services + 0x376;
inline constexpr auto posix_clock_gettime_nid = services::network_posix_nids[2];
inline constexpr uint64_t audio_offset = 0x680, audio2_offset = 0x6a0;

inline constexpr uint64_t ajm_offset = 0x6c0;
inline bool scoped_ajm_call(uint64_t pc, std::string_view module, std::string_view nid) {
    if (module != "libSceAjm.native.prx") return false;
    const auto delta = pc - (scoped_services + ajm_offset);
    const auto& ids = services::scoped_ajm_nids;
    return !(delta % 2) && delta / 2 < ids.size() && ids[delta / 2] == nid;
}

inline bool scoped_audio_call(uint64_t pc, std::string_view module, std::string_view nid) {
    if (module != "libSceAudioOut.prx") return false;
    const auto matches = [&](uint64_t offset, const auto& ids) {
        const auto delta = pc - (scoped_services + offset);
        return !(delta % 2) && delta / 2 < ids.size() && ids[delta / 2] == nid;
    };
    return matches(audio_offset, services::scoped_audio_nids) ||
           matches(audio2_offset, services::scoped_audio2_nids);
}

struct ScopedCall {
    std::string_view dependency, nid;
    uint64_t pc;
    bool terminal;
};

// ps5rs 6122a08e libScePosix.txt. AnyPS5 7251c7a8 Pthread/Posix/Thread.cpp.
inline constexpr std::array<std::string_view, 4> scoped_worker_nids{
    services::posix_thread_create_nid, "OxhIB8LB-PQ", "h9CcP3J0oVM", "FJrT5LuUBAU"
};

inline constexpr std::string_view scoped_kernel_join_nid = "onNY9Byn-W8";
inline constexpr std::string_view scoped_kernel_exit_nid = "3kg7rT0NQIs";
inline constexpr std::string_view posix_equal_nid = "7Xl257M4VNI", posix_detach_nid = "+U1R4WtXvoc";

// scePthreadCreate already has a primary trap and takes the optional name in R8.
constexpr std::string_view scoped_worker_operation(std::string_view nid) {
    if (nid == services::thread_create_nid) return scoped_worker_nids[0];
    if (nid == scoped_kernel_join_nid) return scoped_worker_nids[2];
    if (nid == scoped_kernel_exit_nid) return scoped_worker_nids[3];
    return nid;
}

constexpr uint32_t scoped_worker_result(std::string_view nid, uint32_t error) {
    return error && scoped_worker_operation(nid) != nid ? 0x80020000u | error : error;
}

inline constexpr auto scoped_calls = [] {
    using namespace services;
    std::array<ScopedCall, native_libc_nids.size() + native_libc_terminals.size() +
                           native_web_nids.size() + scoped_app_content_nids.size() + scoped_playgo_nids.size() + scoped_msg_nids.size() + scoped_ampr_nids.size() +
                           scoped_ampr_marker_nids.size() + ampr_sync_nids.size() + ampr_gather_nids.size() +
                           libc_stop_nids.size() + libc_extra_nids.size() + 4> calls{};
    static_assert(2 * calls.size() <= 0x100); // Next range starts at the VM traps.
    size_t i = 0;
    auto add = [&](std::string_view dep, std::string_view nid, bool terminal) {
        calls[i] = {dep, nid, scoped_services + 2 * i, terminal};
        ++i;
    };
    for (auto nid : native_libc_nids) add("libc.prx", nid, false);
    for (auto trap : native_libc_terminals) add("libc.prx", trap.nid, true);
    for (auto nid : native_web_nids) add("libSceNpCppWebApi.prx", nid, false);
    for (auto nid : scoped_app_content_nids) add("libSceAppContent.prx", nid, false);
    for (auto nid : scoped_playgo_nids) add("libScePlayGo.prx", nid, false);
    for (auto nid : scoped_msg_nids) add("libSceMsgDialog.native.prx", nid, false);
    add("libSceCommonDialog.prx", common_used_nid, false);
    for (auto nid : scoped_ampr_nids) add("libSceAmpr.prx", nid, false);
    for (auto nid : scoped_ampr_marker_nids) add("libSceAmpr.prx", nid, false);
    for (auto nid : ampr_sync_nids) add("libSceAmpr.prx", nid, false);
    for (auto nid : ampr_gather_nids) add("libSceAmpr.prx", nid, false);
    for (auto nid : libc_stop_nids) add("libc.prx", nid, true);
    for (auto nid : libc_extra_nids) add("libc.prx", nid, false);
    add("libc.prx", worker_nids.back(), false);
    add(assert_failure.module, assert_failure.nid, true);
    add(cpp_error.module, cpp_error.nid, true);
    return calls;
}();

// Primary handles are shared with the request operations in extended_imports.
inline constexpr std::array<std::string_view, services::scoped_web_nids.size()> web_modules{
    "libSceNet.prx", "libSceNet.prx", "libSceSsl.prx", "libSceSsl.prx",
    "libSceHttp.prx", "libSceHttp.prx", "libSceHttp.prx", "libSceHttp.prx",
    "libSceHttp2.prx", "libSceHttp2.prx",
    "libSceNpWebApi2.prx", "libSceNpWebApi2.prx",
    "libSceNpWebApi2.prx", "libSceNpWebApi2.prx",
    "libSceNpWebApi2.prx", "libSceNpWebApi2.prx",
    "libSceNpWebApi2.prx", "libSceNpWebApi2.prx",
    "libSceNpWebApi2.prx", "libSceNpWebApi2.prx",
    "libSceNpWebApi2.prx", "libSceNpWebApi2.prx",
    "libSceNpWebApi2.prx", "libSceNpWebApi2.prx"
};
// Scoped live dispatch has already checked the primary module and trap.
class ScopedUds {
    services::Sysmodule modules;
    services::Uds uds;
    services::OfflineUdsEvents events;
    services::ScopedUdsProperties properties;
public:
    template<class A> void checkpoint(A& ar) { ar(modules, uds, events, properties); }
    uint32_t load(uint64_t id) {
        if (id != services::uds_module_id) throw std::runtime_error("unsupported_sysmodule_id");
        return modules.load(id);
    }
    bool loaded() const { return modules.uds_loaded(); }
    uint32_t unload() {
        const auto status = modules.unload_uds();
        if (!status && !loaded()) properties.terminate_session(uds, events);
        return status;
    }
    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& mem, const cpu::Registers& r,
                      double real = 0) {
        if (!modules.uds_loaded()) throw std::runtime_error("uds_not_loaded");
        if (nid == services::uds_initialize_nid)
            return uds.initialize(mem, r.rdi, services::Uds::PoolPolicy::offline);
        if (nid == services::uds_create_context_nid)
            return uds.create_context(mem, r.rdi, uint32_t(r.rsi), uint32_t(r.rdx), r.rcx,
                                      services::Uds::ContextPolicy::scoped);
        if (nid == services::uds_create_handle_nid) return uds.create_handle(mem, r.rdi);
        if (nid == services::uds_register_context_nid)
            return uds.register_context(uint32_t(r.rdi), uint32_t(r.rsi), r.rdx,
                                        services::Uds::ContextPolicy::scoped);
        return properties.call(uds, events, nid, mem, r, real);
    }
};

// AnyPS5 7251c7a8 libSceSysmodule/ModuleTable.hpp and Export.cpp.
struct ScopedUpdateModule {
    static constexpr uint64_t id = 0xcc;
    static constexpr std::string_view query_nid = "fMP5NHUOaMk";
    static constexpr std::string_view unload_nid = "eR2bZFAAU0Q";
    uint32_t count{};
    services::ScopedGameUpdate update;

    uint32_t load() {
        if (count == UINT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++count;
        return 0;
    }
    uint32_t unload(uint64_t module) {
        if (module != id) throw std::runtime_error("unsupported_sysmodule_id");
        if (!count) return 0x805a1001;
        if (!--count) update = {};
        return 0;
    }
    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        if (!count) throw std::runtime_error("game_update_not_loaded");
        return update.dispatch(nid, memory, r);
    }
};

inline constexpr uint64_t web_first = scoped_services + 0x500;
inline bool scoped_web_call(uint64_t pc, std::string_view module, std::string_view nid) {
    if (pc < web_first || (pc - web_first) % 2) return false;
    const auto index = (pc - web_first) / 2;
    return index < web_modules.size() && module == web_modules[index] && nid == services::scoped_web_nids[index];
}

inline bool web_identity(const loader::NativeDependency& dep) {
    return dep.abi == 0x209 && dep.library_bits == 1 && dep.module == dep.library &&
           dep.dependency == dep.module + ".prx" && dep.module_bits == (dep.library == "libSceSsl" ? 0x201 : 0x101);
}

inline bool compatible_save_provider(const loader::NativeDependency& dep) {
    if (dep.dependency != "libSceSaveData.native.prx" && dep.dependency != "libSceSaveDataDialog.native.prx" &&
        dep.dependency != "libSceMsgDialog.native.prx") return true;
    if (dep.startup != loader::NativeStartup::stateless || dep.abi != 0x209 ||
        dep.module_bits != 0x101 || dep.library_bits != 1) return false;
    if (dep.dependency == "libSceSaveData.native.prx")
        return dep.module == "libSceSaveData_native" && dep.library == dep.module;
    if (dep.dependency == "libSceSaveDataDialog.native.prx")
        return dep.module == "libSceSaveDataDialog" && dep.library == "libSceSaveDataDialog.native";
    return dep.module == "libSceMsgDialog" && dep.library == "libSceMsgDialog.native";
}

inline void offer_session_services(loader::LinkOptions& options, const services::NativeObjects* objects) {
    using namespace loader;
    add_offline_dependencies(options);
    auto& catalog = options.native_dependencies;
    catalog.push_back({"libSceAmpr.prx", "libSceAmpr", "libSceAmpr",
                       0x101, 1, 0x209, NativeStartup::stateless, {}});
    catalog.push_back({"libSceMsgDialog.native.prx", "libSceMsgDialog", "libSceMsgDialog.native",
                       0x101, 1, 0x209, NativeStartup::stateless, {}});
    catalog.push_back({"libScePlayGo.prx", "libScePlayGo", "libScePlayGo",
                       0x100, 1, 0x209, NativeStartup::stateless, {}});
    catalog.push_back({"libSceAppContent.prx", "libSceAppContentUtil", "libSceAppContent",
                       0x101, 1, 0x209, NativeStartup::stateless, {}});
    catalog.push_back({"libSceNpCppWebApi.prx", "libSceNpCppWebApi", "libSceNpCppWebApi",
                       0x101, 1, 0x209, NativeStartup::stateless, {}});
    catalog.push_back({"libkernel.prx", "libkernel", "libScePosix",
                       0x101, 1, 0x209, NativeStartup::stateless, {}});
    catalog.push_back({"libSceAudioOut.prx", "libSceAudioOut", "libSceAudioOut2",
                       0x101, 1, 0x209, NativeStartup::stateless, {}});
    for (auto& dep : catalog) {
        if (!compatible_save_provider(dep)) continue;
        auto install_group = [&](const auto& nids, uint64_t offset) {
            for (auto nid : nids) {
                std::erase_if(dep.exports, [&](const auto& e) { return e.nid == nid; });
                dep.exports.push_back({std::string(nid), SymbolKind::function, scoped_services + offset});
                offset += 2;
            }
        };
        // Keep the revision and library local to these offers. A kernel
        // or Unity export cannot borrow a POSIX errno wrapper.
        const bool standard = dep.abi == 0x209 && dep.module_bits == 0x101 && dep.library_bits == 1;
        const bool core = standard && dep.startup == NativeStartup::stateless;
        if (core && dep.dependency == "libkernel.prx" && dep.module == "libkernel") {
            if (dep.library == "libScePosix") {
                install_group(std::array{posix_equal_nid, posix_detach_nid}, 0x2d4);
                install_group(services::posix_io_nids, 0x2d8);
                static_assert(0x2d8 + 2 * services::posix_io_nids.size() <= 0x300);
            }
            if (dep.library == "libkernel") {
                install_group(std::array{services::kernel_fchmod_nid}, 0x370);
                // This export is clock_gettime, distinct from sceKernelClockGettime.
                install_group(std::array{posix_clock_gettime_nid}, kernel_posix_clock_trap - scoped_services);
                install_group(services::scoped_kernel_core_nids, 0x380);
                static_assert(0x380 + 2 * services::scoped_kernel_core_nids.size() <= 0x400);
            }
        }
        if (dep.dependency == web_model_module && dep.library == "libSceNpCppWebApi") {
            uint64_t pc = web_model_first;
            for (auto method : web_methods) {
                dep.exports.push_back({std::string(method.nid), SymbolKind::function, pc});
                pc += 2;
            }
        }
        if (core && dep.dependency == services::uds_module && dep.module == dep.library &&
            dep.library == "libSceNpUniversalDataSystem")
            install_group(services::scoped_uds_nids, 0x700);
        if (objects && dep.dependency == "libc.prx") {
            std::erase_if(dep.exports, [](const auto& e) { return e.kind == SymbolKind::data; });
            dep.exports.insert(dep.exports.end(), objects->exports().begin(), objects->exports().end());
        }
        if (dep.dependency == "libc.prx") {
            install_group(std::array{services::cxa_finalize_nid}, 0x110);
            if (objects && objects->supports_bad_cast_d1())
                install_group(std::array{services::bad_cast_d1_nid}, 0x112);
            // Each callable slot can hold an entire checked callback trampoline.
            uint64_t next = traps + 3 * page;
            auto install = [&](std::string_view nid) {
                std::erase_if(dep.exports, [&](const auto& e) { return e.nid == nid; });
                dep.exports.push_back({std::string(nid), SymbolKind::function, next});
                next += 16;
            };
            for (auto nid : services::callback_allocation_nids) install(nid);
            for (auto nid : services::transfer_nids) install(nid);
            for (auto nid : services::scoped_cxx_nids) install(nid);
            install(services::scoped_printf_nid);
            for (auto nid : services::scoped_wide_nids) install(nid);
            for (auto nid : services::ScopedProcess::operator_nids)
                if (!std::ranges::count(services::callback_allocation_nids, nid)) install(nid);
            install(services::scoped_vsnprintf_nid);
            install(services::memalign_nid);
            if (core && dep.module == "libc" && dep.library == "libc") {
                install_group(backtrace_nids, 0x114);
                install_group(services::scoped_catch_nids, 0x118);
                static_assert(0x114 + 2 * backtrace_nids.size() <= 0x118);
                static_assert(0x118 + 2 * services::scoped_catch_nids.size() <= 0x120);
                install_group(std::array{services::scoped_clock_nid, services::mutex_try_nid,
                    services::timed_condition_nid, services::thread_sleep_nid}, 0x120);
                install_group(services::scoped_cxx_lifetime_nids, 0x130);
                static_assert(scoped_services + 0x130 + 2 * services::scoped_cxx_lifetime_nids.size() <= scoped_divide_trap);
                for (auto nid : services::libc_core_nids) {
                    if (nid == services::udivti3_nid) install_group(std::array{nid}, scoped_divide_trap - scoped_services);
                    else install(nid);
                }
            }
            if (next > batch_first) throw std::runtime_error("scoped_callback_batch_collision");
        }
        if (dep.abi == 0x209 && dep.module_bits == 0x100 && dep.library_bits == 1 &&
            dep.dependency == "libSceAvPlayer.native.prx" && dep.module == "libSceAvPlayer" &&
            dep.library == "libSceAvPlayer" && dep.startup == NativeStartup::offline_lazy && dep.exports.empty()) {
            dep.startup = NativeStartup::stateless;
            install_group(services::scoped_av_nids, 0x7b0);
        }
        if (standard && dep.dependency == "libSceAjm.native.prx" && dep.module == "libSceAjm" &&
            dep.library == "libSceAjm" && dep.startup == NativeStartup::offline_lazy && dep.exports.empty()) {
            dep.startup = NativeStartup::stateless;
            install_group(services::scoped_ajm_nids, ajm_offset);
        }
        if (core && dep.dependency == "libSceAudioOut.prx" && dep.module == "libSceAudioOut") {
            if (dep.library == "libSceAudioOut") install_group(services::scoped_audio_nids, audio_offset);
            if (dep.library == "libSceAudioOut2") install_group(services::scoped_audio2_nids, audio2_offset);
        }
        if (core && dep.dependency == "libScePad.prx" && dep.module == "libScePad" && dep.library == dep.module) {
            install_group(services::scoped_pad_nids, 0x620);
            install_group(services::scoped_pad_extra_nids, 0x630);
        }
        if (core && dep.dependency == "libSceVideoOut.prx" && dep.module == "libSceVideoOut" && dep.library == dep.module) {
            install_group(scoped_video_nids, 0x600);
            install_group(scoped_video_extra_nids, scoped_video_extra_offset);
        }
        if (core && dep.dependency == "libSceSystemService.prx" && dep.module == "libSceSystemService" && dep.library == dep.module)
            install_group(services::scoped_platform_nids, 0x650);
        if (dep.dependency == "libSceSysmodule.prx" && dep.library == "libSceSysmodule")
            install_group(std::array{ScopedUpdateModule::unload_nid, ScopedUpdateModule::query_nid}, 0x580);
        if (standard && dep.startup == NativeStartup::offline_lazy && dep.exports.empty() &&
            dep.module == dep.library && dep.dependency == dep.module + ".prx") {
            auto offline = [&](std::string_view library, const auto& nids, uint64_t offset) {
                if (dep.library != library) return;
                dep.startup = NativeStartup::stateless;
                install_group(nids, offset);
            };
            offline("libSceVoiceQoS", services::scoped_voice_extra_nids, 0x780);
            static_assert(0x798 + 2 * services::scoped_signaling_extra_nids.size() <= 0x7a8);
            offline("libSceNpSessionSignaling", services::scoped_signaling_extra_nids, 0x798);
            offline("libSceErrorDialog", services::scoped_error_extra_nids, 0x7a8);
            offline("libSceImeDialog", services::guest_ime_nids, 0x750);
            offline("libSceNpCommerce", services::guest_commerce_nids, 0x760);
            offline("libScePlayerInvitationDialog", services::guest_invitation_nids, 0x770);
            offline("libSceMouse", services::mouse_nids, 0x720);
            offline("libSceAudioIn", services::audio_in_nids, 0x730);
            offline("libSceWebBrowserDialog", services::browser_nids, 0x740);
            static_assert(0x7b0 + 2 * services::scoped_av_nids.size() <= 0x7e4);
            offline("libSceVrSetupDialog", services::guest_vr_setup_nids, 0x7e4);
            offline("libSceWebBrowserDialog", services::browser_cookie_nids, 0x7f0);
            offline("libSceVoiceQoS", services::scoped_voice_nids, 0x5f0);
            offline("libSceGameUpdate", services::scoped_game_update_nids, 0x560);
            offline("libSceNpManager", services::scoped_np_manager_nids, 0x590);
            offline("libSceGameLiveStreaming", services::scoped_stream_nids, 0x5b0);
            offline("libSceNpSessionSignaling", services::scoped_signaling_nids, 0x5c0);
            offline("libSceNpSessionSignaling", services::scoped_signaling_plugin_nids, 0x5c4);
            offline("libSceErrorDialog", services::scoped_error_nids, 0x5d0);
            offline("libSceNpTrophy2", services::scoped_trophy_nids, 0x5e0);
        }
        if (standard && dep.dependency == "libSceJson2.prx" && dep.module == "libSceJson" &&
            dep.library == "libSceJson2" && dep.startup == NativeStartup::offline_lazy && dep.exports.empty()) {
            dep.startup = NativeStartup::stateless;
            install_group(services::scoped_json_nids, 0x540);
        }
        if (dep.dependency == "libSceNpCppWebApi.prx" && dep.library == "libSceNpCppWebApi")
            install_group(services::scoped_np_nids, 0x4c0);
        if (dep.dependency == "libSceShare.prx" && dep.library == "libSceShare" &&
            dep.module == dep.library && dep.startup == NativeStartup::offline_lazy && dep.exports.empty()) {
            dep.startup = NativeStartup::stateless;
            install_group(services::scoped_share_nids, 0x4a0);
        }
        if (dep.dependency == "libSceSaveData.native.prx" && dep.library == "libSceSaveData_native") {
            for (size_t i = 1; i < services::scoped_save_nids.size(); ++i) {
                const auto nid = services::scoped_save_nids[i];
                if (std::ranges::none_of(dep.exports, [&](const auto& e) { return e.nid == nid; }))
                    dep.exports.push_back({std::string(nid), SymbolKind::function, scoped_services + 0x4b0 + 2 * i});
            }
        }
        if (dep.startup == NativeStartup::offline_lazy && web_identity(dep) && dep.exports.empty()) {
            for (size_t i = 0; i < web_modules.size(); ++i) {
                if (dep.dependency != web_modules[i]) continue;
                dep.startup = NativeStartup::stateless;
                dep.exports.push_back({std::string(services::scoped_web_nids[i]),
                                       SymbolKind::function, web_first + 2 * i});
            }
        }
        if (dep.library == "libSceUserService" && dep.dependency == "libSceUserService.prx") {
            // Keep the primary initialization and initial-user traps.
            uint64_t offset = 0x440;
            for (auto nid : services::scoped_user_nids) {
                if (std::ranges::none_of(dep.exports, [&](const auto& e) { return e.nid == nid; }))
                    dep.exports.push_back({std::string(nid), SymbolKind::function, scoped_services + offset});
                offset += 2;
            }
        }
        if (dep.library == "libScePosix") {
            install_group(services::scoped_posix_nids, 0x200);
            install_group(services::scoped_posix_attr_nids, 0x240);
            install_group(services::scoped_posix_key_nids, 0x280);
            install_group(scoped_worker_nids, 0x2a0);
            install_group(services::scoped_posix_sched_nids, 0x2b0);
            install_group(services::scoped_scheduler_nids, 0x2c0);
            install_group(std::array{services::scoped_gettimeofday_nid, scoped_posix_usleep_nid}, 0x2d0);
        }
        if (dep.library == "libkernel") {
            install_group(services::scoped_pthread_nids, 0x300);
            static_assert(0x300 + 2 * services::scoped_pthread_nids.size() <= 0x340);
            install_group(std::array{scoped_usleep_nid}, 0x340);
            dep.exports.push_back({std::string(tls_get_addr_nid), SymbolKind::function, scoped_tls_trap});
            install_group(std::array{scoped_kernel_join_nid, scoped_kernel_exit_nid}, 0x350);
            install_group(services::scoped_event_flag_nids, 0x360);
            install_group(services::scoped_direct_nids, 0x400);
            install_group(std::array{services::scoped_map_nid, services::scoped_batch_nid, scoped_query_nid}, 0x410);
            dep.exports.push_back({std::string(services::reserve_virtual_range_nid),
                                   SymbolKind::function, scoped_services + 0x100});
            dep.exports.push_back({std::string(services::munmap_nid),
                                   SymbolKind::function, scoped_services + 0x102});
        }
        if (dep.dependency == "libc.prx" && (!core || dep.module != "libc" || dep.library != "libc")) continue;
        for (auto call : scoped_calls)
            if (dep.dependency == call.dependency)
                dep.exports.push_back({std::string(call.nid), SymbolKind::function, call.pc});
    }
    // Keep this library separate from the kernel and POSIX export groups.
    catalog.push_back({"libkernel.prx", "libkernel", "libkernel_unity", 0x101, 1, 0x209,
                       NativeStartup::stateless,
                       {{services::install_exception_nid, SymbolKind::function, install_exception_trap},
                        {services::raise_exception_nid, SymbolKind::function, raise_exception_trap}}});
    offer_missing_calls(options);
}

inline void offer_extensions(loader::LinkOptions& options) {
    using namespace loader;
    extend_scoped_dependencies(options);
    for (auto& dep : options.native_dependencies) {
        if (dep.library == "libSceJson2" &&
            (dep.module != "libSceJson" || dep.module_bits != 0x101 || dep.abi != 0x209 ||
             dep.library_bits != 1 || dep.startup != NativeStartup::stateless || dep.exports.empty())) continue;
        // These extend an admitted session provider with the base calls already installed.
        if ((dep.library == "libSceNpTrophy2" || dep.library == "libSceNpUniversalDataSystem") &&
            (!web_identity(dep) || dep.startup != NativeStartup::stateless || dep.exports.empty())) continue;
        if (dep.library == "libSceRudp" || dep.library == "libSceNetCtl" || dep.library == "libSceNpAuth") {
            if (!web_identity(dep) || dep.startup != NativeStartup::offline_lazy) continue;
        } else if (std::ranges::count(web_modules, dep.dependency) &&
                   (!web_identity(dep) || dep.startup != NativeStartup::stateless)) continue;
        if (!compatible_save_provider(dep)) continue;
        uint64_t address = extended_first;
        for (const auto& ext : extended_imports) {
            if (dep.dependency == ext.module && dep.library == ext.library &&
                std::ranges::none_of(dep.exports, [&](const auto& item) { return item.nid == ext.nid; })) {
                if (dep.startup == NativeStartup::offline_lazy) dep.startup = NativeStartup::stateless;
                dep.exports.push_back({std::string(ext.nid), SymbolKind::function, address});
            }
            address += 2;
        }
    }
    ScopedBatches::offer(options);
}

// Keep the profiled launcher's positive-base restriction separate. A
// scoped caller can also raise a signed zero to a nonnegative exponent
// or a finite negative number to an integral exponent.
inline double scoped_pow(double base, double exponent) {
    if (!std::isfinite(base) || !std::isfinite(exponent) ||
        (base == 0 && exponent < 0) || (base < 0 && std::trunc(exponent) != exponent))
        throw std::runtime_error("unsupported_math_argument");
    const double result = std::pow(base, exponent);
    if (!std::isfinite(result)) throw std::runtime_error("unsupported_math_result");
    return result;
}

enum class ScopedTrigInput { other, finite, nonfinite };

// The startup catalog and live slot checks have already qualified the
// importer. Keep primary XMM services on their original trap addresses.
inline bool primary_scalar(cpu::Engine& engine, unsigned thread, uint64_t pc, std::string_view nid,
                           const cpu::Registers& regs, uint64_t errno_address = scoped_errno_address,
                           ScopedTrigInput* input = nullptr) {
    using namespace services;
    auto trig = [&](float x, uint32_t& error, auto finite) {
        if (input) *input = std::isfinite(x) ? ScopedTrigInput::finite : ScopedTrigInput::nonfinite;
        return scoped_trig(x, error, finite);
    };
    // Keep repeated sample generation on the same qualified primary adapter.
    if (nid == sinf_nid) {
        constexpr auto sine = std::ranges::find(adapters, sinf_nid, &Adapter::nid);
        static_assert(sine != adapters.end() && sine->module == "libc");
        if (pc != sine->trap) return false;
        uint32_t error{};
        const auto result = trig(engine.scalar_args(thread)[0], error, guest_sinf);
        publish_scoped_scalar(engine, thread, result, error, errno_address);
        return true;
    }
    auto adapter = std::ranges::find(adapters, pc, &Adapter::trap);
    if (adapter == adapters.end() || adapter->module != "libc" || adapter->nid != nid) return false;
    if (nid == ldexp_nid) {
        engine.set_double_result(thread, guest_ldexp(engine.double_arg(thread), regs.rdi));
        return true;
    }
    constexpr std::array doubles{
        std::pair{log_nid, MathOp::log}, std::pair{exp_nid, MathOp::exp},
        std::pair{pow_nid, MathOp::pow}, std::pair{cos_nid, MathOp::cos},
        std::pair{sin_nid, MathOp::sin}
    };
    for (auto [id, operation] : doubles) {
        if (nid != id) continue;
        const auto base = engine.double_arg(thread);
        engine.set_double_result(thread, operation == MathOp::pow
            ? scoped_pow(base, engine.double_arg(thread, 1)) : guest_math(operation, base));
        return true;
    }
    auto op = std::ranges::find(float_math_imports, nid, &FloatMathImport::nid);
    if (op == float_math_imports.end() && nid != cosf_nid &&
        nid != fmodf_nid && nid != remainderf_nid) return false;
    const auto [x, y] = engine.scalar_args(thread);
    if (nid == sincosf_nid) {
        scoped_sincosf(engine.memory(), x, regs.rdi, regs.rsi);
        return true;
    }
    float result;
    uint32_t error{};
    if (nid == asinf_nid) result = scoped_inverse_trig(nid, x, error);
    else if (nid == cosf_nid) result = trig(x, error, guest_cosf);
    else if (nid == atanf_nid) result = scoped_atan(x);
    else if (nid == atan2f_nid) result = scoped_atan(x, y);
    else if (nid == fmodf_nid) result = guest_fmodf(x, y);
    else if (nid == remainderf_nid) result = guest_remainderf(x, y);
    else if (nid == frexpf_nid) result = guest_frexpf(engine.memory(), x, regs.rdi);
    else result = guest_float_math(op->operation, x, y, regs.rdi);
    publish_scoped_scalar(engine, thread, result, error, errno_address);
    return true;
}

// An absolute relocation may select an interior vtable address. The guest
// object extent, not just the address of its page, must cover that addend.
inline bool scoped_value(const loader::Binding& b, const services::NativeObjects* objects) {
    if (!b.selected || b.selected->source != loader::ProviderSource::runtime) return false;
    const auto& p = *b.selected;
    if (p.identity.kind == loader::SymbolKind::function)
        return !b.addend && b.value == p.address;
    if (p.identity.kind != loader::SymbolKind::data || b.value != p.address + uint64_t(b.addend))
        return false;
    if (p.address == guard) return !b.addend;
    if (!objects) return p.address == object && !b.addend;
    return objects->contains(p.address, b.addend);
}

inline uint64_t dispatch_scoped(cpu::Engine& engine, services::NativeLibc& libc,
                                const loader::Binding& b, uint64_t pc, const cpu::Registers& regs,
                                services::GuestFiles* files = nullptr,
                                services::ScopedAppContent* app = nullptr,
                                services::ScopedPlayGo* playgo = nullptr,
                                services::ScopedDialogs* dialogs = nullptr,
                                ScopedSchedule* schedule = nullptr) {
    using namespace loader;
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    if (b.decision != BindingDecision::bound || b.deferred || !b.selected ||
        b.selected->source != ProviderSource::runtime || b.selected->address != pc ||
        b.value != pc || b.addend || b.symbol.size() != 15 || b.symbol[11] != '#' || b.symbol[13] != '#' ||
        alphabet.find(b.symbol[12]) == alphabet.npos || alphabet.find(b.symbol[14]) == alphabet.npos ||
        (b.type != 1 && b.type != 6 && b.type != 7))
        throw std::runtime_error("invalid_scoped_call");
    std::array<uint8_t, 8> slot{};
    if (!b.target || engine.memory().read(b.target, slot) != cpu::CopyResult::ok ||
        std::bit_cast<uint64_t>(slot) != pc)
        throw std::runtime_error("invalid_scoped_call");
    for (auto call : scoped_calls) {
        if (pc != call.pc || !b.symbol.starts_with(call.nid)) continue;
        const auto& id = b.selected->identity;
        if (id.identifier != b.symbol || id.module != call.dependency || id.abi != 0x209 ||
            id.version != (call.dependency == "libScePlayGo.prx" ? "256/1" : "257/1") || id.kind != SymbolKind::function ||
            b.required.module != id.module || b.required.identifier != id.identifier ||
            b.required.abi != id.abi || b.required.version != id.version || b.required.kind != id.kind)
            break;
        if (call.dependency == "libc.prx") {
            if (call.nid == services::worker_nids.back()) {
                if (!schedule) throw std::runtime_error("missing_scoped_schedule");
                return services::thrd_detach_result(schedule->detach(regs.rdi));
            }
            if (call.nid == services::assert_failure.nid || call.nid == services::cpp_error.nid)
                services::terminal_call(call.nid, engine.memory(), regs);
            if (std::ranges::count(services::libc_stop_nids, call.nid) ||
                std::ranges::count(services::libc_extra_nids, call.nid))
                return services::scoped_libc_extra(call.nid, engine.memory(), regs);
            // Primary fread/ftell/fclose select the stream owner before I/O.
            // Preopened streams retain their original NativeLibc implementation.
            if (files && std::ranges::count(services::native_libc_nids, call.nid) &&
                files->owns_stream(call.nid == services::fread_nid ? regs.rcx : regs.rdi))
                return files->dispatch(call.nid, engine.memory(), regs);
            return libc.dispatch(call.nid, engine.memory(), regs);
        }
        if (call.dependency == "libSceAmpr.prx") {
            if (std::ranges::count(services::ampr_sync_nids, call.nid))
                return services::ampr_sync(call.nid, engine.memory(), regs);
            if (std::ranges::count(services::ampr_gather_nids, call.nid))
                return services::ampr_gather(call.nid, engine.memory(), regs);
            if (std::ranges::count(services::scoped_ampr_marker_nids, call.nid))
                return services::scoped_ampr_marker(call.nid, engine.memory(), regs);
            return services::scoped_ampr(call.nid, engine.memory(), regs);
        }
        if (call.dependency == "libSceMsgDialog.native.prx" || call.dependency == "libSceCommonDialog.prx") {
            if (!dialogs) throw std::runtime_error("missing_dialogs");
            return dialogs->dispatch(call.nid, engine.memory(), regs.rdi);
        }
        if (call.dependency == "libScePlayGo.prx") {
            if (!playgo) throw std::runtime_error("missing_playgo");
            return playgo->dispatch(call.nid, engine.memory(), regs);
        }
        if (call.dependency == "libSceAppContent.prx") {
            if (!app) throw std::runtime_error("missing_app_content");
            return app->dispatch(call.nid, engine.memory(), regs);
        }
        for (size_t i = 0; i < services::native_web_nids.size(); ++i)
            if (call.nid == services::native_web_nids[i])
                return services::native_web(engine, static_cast<services::NativeWeb>(i), regs);
    }
    throw std::runtime_error("invalid_scoped_call");
}
}
