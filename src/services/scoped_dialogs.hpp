#pragma once
#include "services/dialogs.hpp"
#include <array>
#include <cstring>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e libSceMsgDialog.txt and libSceCommonDialog.txt.
// AnyPS5 7251c7a8 libSceSysmodule/ModuleTable.hpp and
// libSce{CommonDialog,MsgDialog.native}/Export.cpp. No modal UI is opened.
inline constexpr std::array<std::string_view, 5> scoped_msg_nids{
    "lDqxaY1UbEo", "6fIC3XKt2k0", "ePw-kqZmelo", "b06Hh0DPEaE", "Lr8ovHH9l6A"
};
inline constexpr std::string_view common_used_nid = "BQ3tey0JmQM";

class ScopedDialogs {
    Dialogs common;
    uint32_t loads{};
    bool initialized{}, finished{};

    // AnyPS5 7251c7a8 MsgDialogParam.hpp and libSceMsgDialog.native/
    // {Export,Result}.cpp. Use the headless result only for a plain OK
    // notice. Never decide a multi-button prompt or complete a progress UI.
    uint32_t open(cpu::GuestMemory& memory, uint64_t address) {
        if (!initialized) return 0x80b80003;
        if (!address) return 0x80b8000d;
        auto read = [&](uint64_t at, auto& bytes) {
            if (!at || at > UINT64_MAX - (bytes.size() - 1) ||
                memory.read(at, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("message_dialog_read_denied");
        };
        std::array<uint8_t, 96> args{};
        std::array<uint8_t, 16> user{};
        read(address, args);
        uint32_t mode, button;
        uint64_t data, message;
        std::memcpy(&mode, args.data()+56, 4);
        if (mode != 1) throw std::runtime_error("unsupported_message_dialog_mode");
        std::memcpy(&data, args.data()+64, 8);
        read(data, user);
        std::memcpy(&button, user.data(), 4);
        std::memcpy(&message, user.data()+8, 8);
        for (unsigned i = 0; i < 1024; ++i) {
            std::array<uint8_t, 1> c{};
            if (message > UINT64_MAX - i) throw std::runtime_error("message_dialog_read_denied");
            read(message + i, c);
            if (c[0]) continue;
            if (!i) throw std::runtime_error("empty_message_dialog");
            if (button == 1 || button == 3 || button == 4)
                throw std::runtime_error("message_dialog_requires_choice");
            if (button) throw std::runtime_error("unsupported_message_dialog_buttons");
            finished = true;
            return 0;
        }
        throw std::runtime_error("unterminated_message_dialog");
    }
public:
    template<class A> void checkpoint(A& ar) { ar(common, loads, initialized, finished); }

    static constexpr uint16_t save_module_id = 0xa0;
    bool save_initialized() const { return common.save_dialog_initialized(); }
    void reset_save() { common.scoped_save_dialog_terminate(); }
    uint32_t save(std::string_view nid, bool loaded) {
        if (!loaded) throw std::runtime_error("save_dialog_not_loaded");
        if (nid == save_dialog_initialize_nid) return common.scoped_save_dialog_initialize();
        if (nid == save_dialog_update_nid) return save_initialized() ? 1 : 0;
        if (nid == "YuH2FA7azqQ") return common.scoped_save_dialog_terminate();
        throw std::runtime_error("unsupported_save_dialog");
    }

    static constexpr uint16_t module_id = 164;
    uint32_t unload() {
        if (!loads) return 0x805a1001u;
        if (!--loads) { initialized = finished = false; }
        return 0;
    }
    uint32_t load_count() const { return loads; }
    uint32_t load() {
        if (loads == INT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++loads;
        return 0;
    }
    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, uint64_t argument) {
        if (nid == common_dialog_initialize_nid)
            return common.common_initialized() ? 0x80b80002 : common.initialize_common();
        if (nid == common_used_nid) return 0;
        if (!loads) throw std::runtime_error("message_dialog_not_loaded");
        if (nid == scoped_msg_nids[0]) {
            if (initialized) return 0x80b80004;
            initialized = true;
            return 0;
        }
        if (nid == scoped_msg_nids[1]) return finished ? 3 : initialized ? 1 : 0;
        if (nid == scoped_msg_nids[2]) {
            if (!initialized) return 0x80b80003;
            initialized = finished = false;
            return 0;
        }
        if (nid == scoped_msg_nids[3]) return open(memory, argument);
        if (nid == scoped_msg_nids[4]) {
            if (!initialized) return 0x80b80003;
            if (!argument) return 0x80b8000d;
            if (!finished) return 0x80b80005;
            const std::array<uint8_t, 44> result{0,0,0,0,0,0,0,0,1};
            return argument <= UINT64_MAX - 43 &&
                   memory.write(argument, result) == cpu::CopyResult::ok ? 0 : 0x80b8000d;
        }
        throw std::runtime_error("unsupported_message_dialog");
    }
};
}
