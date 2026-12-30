#pragma once
#include "services/dialogs.hpp"
#include "services/scoped_system_extra.hpp"

namespace ps5::services {
// ps5rs 6122a08e libSce{MsgDialog,CommonDialog,SaveDataDialog}.txt.
// AnyPS5 7251c7a8 libSceSysmodule/ModuleTable.hpp and
// libSce{CommonDialog,MsgDialog.native,SaveDataDialog.native}/Export.cpp.
inline constexpr std::array<std::string_view, 5> scoped_msg_nids{
    "lDqxaY1UbEo", "6fIC3XKt2k0", "ePw-kqZmelo", "b06Hh0DPEaE", "Lr8ovHH9l6A"
};
inline constexpr std::array<std::string_view, 4> scoped_msg_extra_nids{
    "HTrcDKlFKuM", "Gc5k1qcK4fs", "wTpfglkmv34", "6H-71OdrpXM"
};
inline constexpr std::array<std::string_view, 5> scoped_save_dialog_extra_nids{
    "ERKzksauAJA", "en7gNVnh878", "fH46Lag88XY", "V-uEeFKARJU", "hay1CfTmLyA"
};
inline constexpr std::string_view common_used_nid = "BQ3tey0JmQM";

class ScopedDialogs {
    using Memory = cpu::GuestMemory;
    static constexpr uint32_t initialized = 1, running = 2, finished = 3;
    static constexpr uint32_t parameter = 0x80b80001, inactive = 0x80b80003, already = 0x80b80004,
        unfinished = 0x80b80005, state = 0x80b80006, invalid = 0x80b8000a,
        not_running = 0x80b8000b, missing = 0x80b8000d;
    struct Progress {
        uint32_t status{}, percent{};

        // Polling never advances a guest-owned progress bar. Only an
        // explicit close after 100% completes it. Earlier closes cancel.
        uint32_t change(bool close, bool increment, uint32_t target, uint32_t value, uint32_t error) {
            if (status != running) return not_running;
            if (close) status = finished;
            else if (target || (!increment && value > 100)) return error;
            else if (increment) percent += std::min(value, 100 - percent);
            else percent = value;
            return 0;
        }
    };
    bool common_initialized{};
    uint32_t loads{};
    Progress message{};
    struct Save {
        Progress bar;
        uint32_t mode{};
        uint64_t user{};
        std::array<uint8_t, 32> directory{};
    } dialog;

    static constexpr size_t text_limit = 1024;
    static std::optional<size_t> text_length(Memory& memory, uint64_t address) {
        for (size_t i = 0; i < text_limit; ++i) {
            uint8_t c{};
            if (address > UINT64_MAX - i || !scoped_io::get(memory, address + i, c)) return {};
            if (!c) return i;
        }
        return text_limit;
    }

    // MsgDialogParam.hpp and libSceMsgDialog.native/{Export,Result}.cpp.
    // A plain OK notice needs no choice. Never decide a multi-button prompt.
    uint32_t open(Memory& memory, uint64_t address) {
        if (!message.status) return inactive;
        if (message.status == running) return state;
        if (!address) return missing;
        struct Param { uint8_t prefix[56]; uint32_t mode, pad; uint64_t user, rest[3]; } p{};
        struct User { uint32_t button, pad; uint64_t text; } user{};
        static_assert(sizeof(p) == 96 && sizeof(user) == 16);
        if (!scoped_io::get(memory, address, p)) throw std::runtime_error("message_dialog_read_denied");
        if (p.mode == 2) {
            message = {running};
            return 0;
        }
        if (p.mode != 1) throw std::runtime_error("unsupported_message_dialog_mode");
        if (!scoped_io::get(memory, p.user, user)) throw std::runtime_error("message_dialog_read_denied");
        const auto length = text_length(memory, user.text);
        if (!length) throw std::runtime_error("message_dialog_read_denied");
        if (!*length) throw std::runtime_error("empty_message_dialog");
        if (*length == text_limit) throw std::runtime_error("unterminated_message_dialog");
        if (user.button == 1 || user.button == 3 || user.button == 4)
            throw std::runtime_error("message_dialog_requires_choice");
        if (user.button) throw std::runtime_error("unsupported_message_dialog_buttons");
        message = {finished, 100};
        return 0;
    }

    // AnyPS5 SaveDataDialog.hpp. Read only the older SDK prefix through
    // user_data and validate the items before replacing a finished result.
    uint32_t open_save(Memory& m, uint64_t address) {
        if (!dialog.bar.status || dialog.bar.status == running) return state;
        struct Param {
            uint8_t prefix[52];
            uint32_t mode;
            uint64_t display, animation, items, options[4], user;
        } p{};
        struct Items { uint64_t user, title, names; uint32_t count, pad; } items{};
        static_assert(sizeof(p) == 120 && sizeof(items) == 32);
        if (!scoped_io::get(m, address, p) || (p.items && !scoped_io::get(m, p.items, items))) return missing;
        Save next{};
        if (items.names) {
            if (items.count > 4096) return parameter; // bounded guest list
            for (uint64_t i = 0; i < items.count; ++i) {
                const auto offset = i * next.directory.size();
                if (items.names > UINT64_MAX - offset ||
                    !scoped_io::get(m, items.names + offset, next.directory)) return missing;
                if (next.directory.front()) {
                    if (std::ranges::find(next.directory, 0) == next.directory.end()) return missing;
                    break;
                }
            }
        }
        if (!p.mode || p.mode > 5) return parameter;
        next.user = p.user;
        next.mode = p.mode;
        // A headless selection or prompt is cancelled, never accepted.
        next.bar.status = p.mode == 5 ? running : finished;
        dialog = next;
        return 0;
    }

    uint32_t save_result(Memory& m, uint64_t address) const {
        if (dialog.bar.status != finished) return unfinished;
        struct Result {
            uint32_t mode, result, button, pad;
            uint64_t directory, param, user;
        } r{};
        static_assert(sizeof(r) == 40);
        if (!scoped_io::get(m, address, r)) return missing;
        const bool cancelled = dialog.bar.percent != 100;
        auto name = dialog.directory;
        if (cancelled) name.front() = 0;
        const auto end = std::ranges::find(name, 0);
        if (end == name.end()) return missing;
        const size_t length = 1 + (end - name.begin());
        // Preserve the caller's padding, parameter pointer and reserved
        // suffix. Check the optional output before committing either result.
        if (r.directory) {
            std::array<uint8_t, 32> prior{};
            auto out = std::span(prior).first(length);
            if (r.directory > UINT64_MAX - (length - 1) ||
                m.read(r.directory, out) != cpu::CopyResult::ok ||
                m.write(r.directory, out) != cpu::CopyResult::ok) return missing;
        }
        r.mode = dialog.mode;
        r.result = cancelled;
        r.button = !cancelled;
        r.user = dialog.user;
        if (!scoped_io::put(m, address, r)) return missing;
        if (!r.directory) return 0;
        return m.write(r.directory, std::span(name).first(length)) == cpu::CopyResult::ok ? 0 : missing;
    }

public:
    template<class A> void checkpoint(A& ar) { ar(common_initialized, loads, message, dialog); }

    static constexpr uint16_t save_module_id = 0xa0;
    bool save_initialized() const { return dialog.bar.status != 0; }
    void reset_save() { dialog = {}; }
    uint32_t save(std::string_view nid, bool loaded) {
        if (!loaded) throw std::runtime_error("save_dialog_not_loaded");
        if (nid == save_dialog_initialize_nid) {
            if (save_initialized()) return already;
            dialog.bar.status = initialized;
            return 0;
        }
        if (nid == save_dialog_update_nid || nid == scoped_save_dialog_extra_nids[0]) return dialog.bar.status;
        if (nid == scoped_save_dialog_extra_nids[1]) return 1;
        if (nid == "YuH2FA7azqQ") {
            if (!save_initialized()) return inactive;
            reset_save();
            return 0;
        }
        throw std::runtime_error("unsupported_save_dialog");
    }
    uint32_t save(std::string_view nid, bool loaded, Memory& m, const cpu::Registers& r) {
        if (!loaded) throw std::runtime_error("save_dialog_not_loaded");
        if (nid == "4tPhsP6FpDI") return open_save(m, r.rdi);
        if (nid == "yEiJ-qqr6Cg") return save_result(m, r.rdi);
        const auto& [status, ready, close, inc, set] = scoped_save_dialog_extra_nids;
        if (nid == close || nid == inc || nid == set)
            return dialog.bar.change(nid == close, nid == inc, uint32_t(r.rdi), uint32_t(r.rsi), parameter);
        return save(nid, loaded);
    }

    static constexpr uint16_t module_id = 164;
    uint32_t unload() {
        if (!loads) return 0x805a1001u;
        if (!--loads) message = {};
        return 0;
    }
    uint32_t load_count() const { return loads; }
    uint32_t load() {
        if (loads == INT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++loads;
        return 0;
    }
    uint32_t dispatch(std::string_view nid, Memory& memory, uint64_t argument, uint64_t value = 0) {
        if (nid == common_dialog_initialize_nid) {
            if (common_initialized) return 0x80b80002;
            common_initialized = true;
            return 0;
        }
        if (nid == common_used_nid) return message.status == running || dialog.bar.status == running;
        if (!loads) throw std::runtime_error("message_dialog_not_loaded");
        const auto& [init, update, term, show, result] = scoped_msg_nids;
        const auto& [close, inc, set, set_text] = scoped_msg_extra_nids;
        if (nid == init) {
            if (message.status) return already;
            message.status = initialized;
            return 0;
        }
        if (nid == update) return message.status;
        if (nid == term) {
            if (!message.status) return inactive;
            message = {};
            return 0;
        }
        if (nid == show) return open(memory, argument);
        if (nid == result) {
            if (!message.status) return inactive;
            if (!argument) return missing;
            if (message.status != finished) return unfinished;
            const bool cancelled = message.percent != 100;
            const std::array<uint32_t, 11> out{0, cancelled, !cancelled};
            return scoped_io::put(memory, argument, out) ? 0 : missing;
        }
        if (nid == close || nid == inc || nid == set)
            return message.change(nid == close, nid == inc, uint32_t(argument), uint32_t(value), invalid);
        if (nid == set_text) {
            if (message.status != running) return not_running;
            if (uint32_t(argument)) return invalid;
            return text_length(memory, value).value_or(text_limit) < text_limit ? 0 : missing;
        }
        throw std::runtime_error("unsupported_message_dialog");
    }
};
}
