#pragma once

#include "ps5/loader.hpp"

namespace ps5::runtime::live_profile {
// Host module identities cross-checked against AnyPS5 7251c7a8 core/libs/prx.
// As in core/relinker/relinker/src/guest/GuestModuleBuilder.cpp, use both
// relocation tables to distinguish declared modules from actual references.
// These local offline policies supply neither code nor data. The loader must
// prove no startup use, and every lazy call still stops at its unresolved trap.
inline void add_offline_dependencies(loader::LinkOptions& options) {
    using loader::NativeStartup;
    auto add = [&](std::string file, std::string module, std::string library,
                   uint16_t version = 0x101, NativeStartup policy = NativeStartup::offline_lazy) {
        options.native_dependencies.push_back({file + ".prx", std::move(module), std::move(library),
                                               version, 1, 0x209, policy, {}});
    };
    for (auto name : {"libSceAcm", "libSceAudioIn", "libSceErrorDialog",
                      "libSceFiber", "libSceGameLiveStreaming", "libSceGameUpdate",
                      "libSceHttp", "libSceHttp2", "libSceImeDialog", "libSceMouse",
                      "libSceNet", "libSceNetCtl", "libSceNpAuth", "libSceNpCommerce",
                      "libSceNpManager", "libSceNpSessionSignaling", "libSceNpTrophy2",
                      "libSceNpWebApi2", "libScePlayerInvitationDialog", "libSceShare",
                      "libSceVoiceQoS", "libSceVrSetupDialog", "libSceWebBrowserDialog"})
        add(name, name, name);
    add("libSceAjm.native", "libSceAjm", "libSceAjm");
    add("libSceAvPlayer.native", "libSceAvPlayer", "libSceAvPlayer", 0x100);
    add("libSceJson2", "libSceJson", "libSceJson2");
    add("libSceSsl", "libSceSsl", "libSceSsl", 0x201);
    for (auto name : {"libSceIme", "libSceRandom", "libSceContentExport"})
        add(name, name, name, 0x101, NativeStartup::offline_unused);
}

// Additional scoped declarations with no host implementation. A referenced
// function must be lazy and still stops at its unresolved trap. Keep these
// separate from the original, stricter offline inventory.
inline void extend_scoped_dependencies(loader::LinkOptions& options) {
    using loader::NativeStartup;
    for (auto& dep : options.native_dependencies) {
        // Plugins may declare a library without referencing it. The loader
        // still verifies both namespace IDs, their versions and the ABI.
        if (dep.dependency == "libSceMouse.prx" || dep.dependency == "libSceRtc.prx" ||
            dep.dependency == "libSceUserService.prx" || dep.dependency == "libSceCommonDialog.prx")
            dep.allow_unused = true;
        if (dep.startup == NativeStartup::offline_unused &&
            (dep.module == "libSceIme" || dep.module == "libSceRandom" || dep.module == "libSceContentExport")) {
            dep.startup = NativeStartup::offline_lazy;
            dep.allow_unused = true;
        }
    }
    auto add = [&](std::string file, std::string module, std::string library,
                   uint16_t version = 0x101, NativeStartup policy = NativeStartup::offline_lazy) {
        options.native_dependencies.push_back({file + ".prx", std::move(module), std::move(library),
                                               version, 1, 0x209, policy, {}});
    };
    add("libScePsml_debug", "libScePsml", "libScePsml_mfsr2");
    add("libSceFont-module", "libSceFont", "libSceFont");
    add("libSceContentSearch", "libSceContentSearch", "libSceContentSearch", 0x100);
    for (auto name : {"libSceVoice", "libSceContentDelete", "libSceSigninDialog", "libSceSharePlay",
                      "libSceNpEntitlementAccess", "libSceTextToSpeech2", "libSceRemoteplay", "libSceRudp"})
        add(name, name, name);
    add("libSceNpUtility", "libSceNpUtility", "libSceNpUtility");
    options.native_dependencies.back().allow_unused = true;
    for (auto name : {"libSceRazorCpu", "libSceAudio3d"})
        add(name, name, name, 0x101, NativeStartup::offline_unused);
}
}
