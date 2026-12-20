#pragma once
#include "services/dialogs.hpp"
#include <array>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e libSceMsgDialog.txt and libSceCommonDialog.txt.
// AnyPS5 7251c7a8 libSceSysmodule/ModuleTable.hpp and
// libSce{CommonDialog,MsgDialog.native}/Export.cpp. No modal UI is opened.
inline constexpr std::array<std::string_view, 3> scoped_msg_nids{
    "lDqxaY1UbEo", "6fIC3XKt2k0", "ePw-kqZmelo"
};
inline constexpr std::string_view common_used_nid = "BQ3tey0JmQM";

class ScopedDialogs {
    Dialogs common;
    uint32_t loads{};
    bool initialized{};
public:
    static constexpr uint16_t module_id = 164;
    uint32_t load() {
        if (loads == INT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++loads;
        return 0;
    }
    uint32_t dispatch(std::string_view nid) {
        if (nid == common_dialog_initialize_nid)
            return common.common_initialized() ? 0x80b80002 : common.initialize_common();
        if (nid == common_used_nid) return 0;
        if (!loads) throw std::runtime_error("message_dialog_not_loaded");
        if (nid == scoped_msg_nids[0]) {
            if (initialized) return 0x80b80004;
            initialized = true;
            return 0;
        }
        if (nid == scoped_msg_nids[1]) return initialized ? 1 : 0;
        if (nid == scoped_msg_nids[2]) {
            if (!initialized) return 0x80b80003;
            initialized = false;
            return 0;
        }
        throw std::runtime_error("unsupported_message_dialog");
    }
};
}
