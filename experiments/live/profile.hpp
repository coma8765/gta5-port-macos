#pragma once
#include "ps5/loader.hpp"

namespace ps5::runtime::live_profile {
inline constexpr uint64_t page = 4096, object = 0x61000000, guard = object + page;
inline constexpr uint64_t first = 0x70000000, callbacks = first + page, top = 0x7fff0000;

// Closed provider set for this prefix only. None load guest libraries, run
// constructors or consume TLS. Every call stops, including named exports.
inline loader::LinkOptions profile() {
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
                      "libSceNpGameIntent", "libScePad", "libSceCommonDialog", "libSceRtc"})
        add(name, name, name);
    add("libSceSaveData.native", "libSceSaveData_native", "libSceSaveData_native");
    add("libSceSaveDataDialog.native", "libSceSaveDataDialog", "libSceSaveDataDialog.native");
    add("libkernel", "libkernel", "libkernel", {{"f7uOxY9mM1U", SymbolKind::data, guard}});
    add("libc", "libc", "libc", {{"P330P3dFF68", SymbolKind::data, object},
                                {"gQX+4GDQjpM", SymbolKind::function, first + 1},
                                {"tIhsqj0qsFE", SymbolKind::function, first + 2},
                                {"bzQExy189ZI", SymbolKind::function, first}});
    return options;
}
}
