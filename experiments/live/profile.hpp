#pragma once
#include "ps5/loader.hpp"
#include "services/game_intent.hpp"
#include "services/video_out.hpp"

namespace ps5::runtime::live_profile {
inline constexpr uint64_t page = 4096, object = 0x61000000, guard = object + page;
inline constexpr uint64_t traps = 0x70000000, first = traps + 3, callbacks = traps + page, top = 0x7fff0000;

inline constexpr uint64_t exit_trap = traps + 16;

// No guest library initialization or TLS. Registration state belongs to Session.
inline constexpr std::array constructor_nids{"1D0H2KNjshE", "8zTFvBIAIN8", "tsvEmnenz48", "YaHc3GS7y7g"};
inline constexpr uint64_t service_base = traps + 32;
inline constexpr uint64_t intent_trap = service_base + 2 * constructor_nids.size();
inline constexpr uint64_t video_trap = intent_trap + 2;
inline loader::LinkOptions profile(bool register_callbacks = false, bool initialize = false,
                                   bool intent = false, bool video = false) {
    using namespace loader;
    LinkOptions options;
    auto add = [&](std::string name, std::string module, std::string library,
                   std::vector<NativeExport> exports = {}) {
        options.native_dependencies.push_back({name + ".prx", module, library,
            0x101, 1, 0x209, NativeStartup::stateless, std::move(exports)});
    };
    for (auto name : {"libSceAgcDriver", "libSceAgc", "libSceUserService",
                      "libSceNpUniversalDataSystem", "libSceNgs2", "libSceAudioOut",
                      "libSceSysmodule", "libSceSystemService", "libSceVideoOut",
                      "libSceNpGameIntent", "libScePad", "libSceCommonDialog", "libSceRtc"}) {
        add(name, name, name);
        if (video && std::string_view(name) == "libSceVideoOut")
            options.native_dependencies.back().exports.push_back(
                {services::video_out_open_nid, SymbolKind::function, video_trap});
        if (intent && std::string_view(name) == "libSceNpGameIntent")
            options.native_dependencies.back().exports.push_back(
                {services::game_intent_nid, SymbolKind::function, intent_trap});
    }
    add("libSceSaveData.native", "libSceSaveData_native", "libSceSaveData_native");
    add("libSceSaveDataDialog.native", "libSceSaveDataDialog", "libSceSaveDataDialog.native");
    add("libkernel", "libkernel", "libkernel", {{"f7uOxY9mM1U", SymbolKind::data, guard}});
    add("libc", "libc", "libc", {{"P330P3dFF68", SymbolKind::data, object},
                                {"gQX+4GDQjpM", SymbolKind::function, traps + 1},
                                {"tIhsqj0qsFE", SymbolKind::function, traps + 2},
                                {"bzQExy189ZI", SymbolKind::function, first}});
    if (register_callbacks)
        options.native_dependencies.back().exports.push_back(
            {"8G2LB+A3rzg", SymbolKind::function, exit_trap});
    if (initialize)
        for (size_t i = 0; i < constructor_nids.size(); ++i)
            options.native_dependencies.back().exports.push_back(
                {constructor_nids[i], SymbolKind::function, service_base + 2 * i});
    return options;
}
}
