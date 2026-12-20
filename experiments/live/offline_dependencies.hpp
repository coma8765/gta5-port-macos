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
    for (auto name : {"libSceAcm", "libSceAmpr", "libSceAudioIn", "libSceErrorDialog",
                      "libSceFiber", "libSceGameLiveStreaming", "libSceGameUpdate",
                      "libSceHttp", "libSceHttp2", "libSceImeDialog", "libSceMouse",
                      "libSceNet", "libSceNetCtl", "libSceNpAuth", "libSceNpCommerce",
                      "libSceNpManager", "libSceNpSessionSignaling", "libSceNpTrophy2",
                      "libSceNpWebApi2", "libScePlayerInvitationDialog", "libSceShare",
                      "libSceVoiceQoS", "libSceWebBrowserDialog"})
        add(name, name, name);
    add("libSceAjm.native", "libSceAjm", "libSceAjm");
    add("libSceAppContent", "libSceAppContentUtil", "libSceAppContent");
    add("libSceAvPlayer.native", "libSceAvPlayer", "libSceAvPlayer", 0x100);
    add("libSceJson2", "libSceJson", "libSceJson2");
    add("libSceMsgDialog.native", "libSceMsgDialog", "libSceMsgDialog.native");
    add("libScePlayGo", "libScePlayGo", "libScePlayGo", 0x100);
    add("libSceSsl", "libSceSsl", "libSceSsl", 0x201);
    for (auto name : {"libSceIme", "libSceRandom", "libSceContentExport"})
        add(name, name, name, 0x101, NativeStartup::offline_unused);
}
}
