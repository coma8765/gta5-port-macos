#pragma once
#include "scoped_user.hpp"
#include <cstring>

namespace ps5::services {
// ps5rs libSceImeDialog, libSceNpCommerce and libScePlayerInvitationDialog.
inline constexpr std::array<std::string_view, 6> guest_ime_nids{
    "NUeBrN7hzf0", "oBmw4xrmfKs", "IADmD4tScBY", "x01jxu+vxlc", "gyTyVn+bXMw", "CRD+jSErEJQ"};
inline constexpr std::array<std::string_view, 8> guest_commerce_nids{
    "0aR2aWmQal4", "DfSCDRA3EjY", "LR5cwFMMCVE", "r42bWcQbtZY", "m-I92Ab50W8", "dsqCVsNM0Zg", "DHmwsa6S8Tc",
    "uKTDW8hk-ts"};
inline constexpr std::array<std::string_view, 5> guest_invitation_nids{
    "JDwx3Bl4bB4", "rKPTlHwGa4k", "kFhuwHrIUqs", "gDm5a6GSE94", "AhqlQ8cngrk"};
// tools/import_trace.py nid() applied to the AnyPS5 libSceVrSetupDialog exports.
inline constexpr std::array<std::string_view, 6> guest_vr_setup_nids{
    "sTFqbfXJGG4", "loE6cNuCUtk", "KHfpjj9Pucg", "-umGRHNUiZU", "ZeYpKhsLfG0", "zdgiIPRqET4"};

// AnyPS5 7251c7a8 libSceCommonDialog/CommonDialog.hpp and
// libSceNpCommerce/Export.cpp:24-46,85-174. Modern SDK, single offline
// user. No store authorization, messages, text input or host UI.
class ScopedGuestDialogs {
    uint32_t ime{}, end_status{}, commerce{}, invitation{}, vr{};
    uint64_t user_data{};
    // Headless store overlay request. Preserve the signed guest position
    // verbatim. No purchase, store connection or host UI is implied.
    int32_t icon_position{};
    bool icon_visible{};
    static constexpr uint32_t uninitialized = 0x80b80003, already = 0x80b80004,
        unfinished = 0x80b80005, invalid = 0x80b8000a, missing = 0x80b8000d;
    static constexpr uint32_t bad_address = 0x80bc0031, not_open = 0x80bc0002, unused = 0x80bc0107;

    static bool read(cpu::GuestMemory& m, uint64_t p, auto& value) {
        return p && p <= UINT64_MAX - (sizeof(value) - 1) &&
            m.read(p, {reinterpret_cast<uint8_t*>(&value), sizeof(value)}) == cpu::CopyResult::ok;
    }
    static bool write(cpu::GuestMemory& m, uint64_t p, const auto& value) {
        return p && p <= UINT64_MAX - (sizeof(value) - 1) &&
            m.write(p, {reinterpret_cast<const uint8_t*>(&value), sizeof(value)}) == cpu::CopyResult::ok;
    }

    // libSceVrSetupDialog/Export.cpp. With no headset, valid requests
    // finish immediately with the cancellation result, never a device setup.
    uint32_t vr_setup(std::string_view nid, cpu::GuestMemory& m, uint64_t p) {
        constexpr uint32_t inactive = 0x8a7c0001, bad = 0x8a7c0003, busy = 0x8a7c0005;
        const auto& [init, open, update, result, close, term] = guest_vr_setup_nids;
        if (nid == init) {
            if (vr) return 0x8a7c0002;
            vr = 1;
            return 0;
        }
        if (nid == update) return vr;
        if (nid == open) {
            struct Param { uint64_t size; uint8_t reserved[2], data[46]; } param{};
            static_assert(sizeof(Param) == 56);
            if (!read(m, p, param) || param.size != sizeof(param) || param.reserved[0] || param.reserved[1])
                return bad;
            if (!vr) return inactive;
            vr = 3;
            return 0;
        }
        if (nid == result && !p) return bad;
        if (!vr) return inactive;
        if (nid == result) {
            // Even a premature query writes the canceled result before BUSY.
            if (!write(m, p, uint32_t{1})) return bad;
            return vr == 3 ? 0 : busy;
        }
        if (nid == term) vr = 0;
        return 0; // Close preserves the status of a finished setup.
    }

    uint32_t store_open(cpu::GuestMemory& m, uint64_t p) {
        struct Request {
            uint64_t base_size;
            uint8_t base_reserved[36];
            uint32_t magic, size, user, mode, option;
            uint64_t products;
            uint32_t count, padding;
            uint64_t argument, cookie;
            uint8_t reserved[32];
        } q{};
        static_assert(sizeof(q) == 128);
        if (!read(m, p, q)) return missing;
        auto nonzero = [](uint8_t x) { return x != 0; };
        if (q.base_size != 48 || q.magic != uint32_t(p) - 1060003575u ||
            std::ranges::any_of(q.base_reserved, nonzero)) return invalid;
        if (!commerce) return uninitialized;
        if (q.size != sizeof(q) || q.user != ScopedUser::initial_user || q.option > 7 ||
            std::ranges::any_of(q.reserved, nonzero)) return invalid;
        if (q.mode == 5) {
            if (q.count || q.argument != 1) return invalid;
        } else if (q.mode > 4 || bool(q.products) != bool(q.count) ||
                   q.count > (q.mode >= 3 ? 10u : 1u) ||
                   (!q.count && (q.mode == 1 || q.mode == 3))) return invalid;
        user_data = q.cookie;
        commerce = 3;
        return 0;
    }

    // AnyPS5 libSceImeDialog/Export.cpp:254-290,299-386 and SceTypes.hpp.
    uint32_t ime_open(cpu::GuestMemory& m, uint64_t p, uint64_t extended) {
        if (ime) return 0x80bc0001;
        std::array<uint8_t, 96> param{};
        std::array<uint8_t, 136> ext{};
        if (!read(m, p, param) || (extended && !read(m, extended, ext))) return bad_address;
        uint32_t length{};
        uint64_t text{};
        std::memcpy(&length, param.data()+36, 4);
        std::memcpy(&text, param.data()+40, 8);
        if (!length || length > 2048) return 0x80bc0016;
        for (uint32_t i = 0; i < length; ++i) {
            uint16_t unit{};
            if (text > UINT64_MAX - i*2 || !read(m, text + i*2, unit)) return 0x80bc0017;
            if (!unit) break;
        }
        ime = 1;
        return 0;
    }

    static uint32_t panel(cpu::GuestMemory& m, uint64_t width, uint64_t height) {
        uint32_t prior{}, probe{};
        if (!read(m, width, prior) || !read(m, height, probe) ||
            !write(m, width, uint32_t{1920})) return bad_address;
        if (write(m, height, uint32_t{1080})) return 0;
        if (!write(m, width, prior)) throw std::runtime_error("ime_panel_rollback_failed");
        return bad_address;
    }

public:
    bool store_icon_visible() const { return icon_visible; }
    int32_t store_icon_position() const { return icon_position; }
    template<class A> void checkpoint(A& ar) {
        ar(ime, end_status, commerce, invitation, vr, user_data, icon_position, icon_visible);
    }
    void reset(uint32_t id) {
        if (id == 0x96) ime = end_status = 0;
        if (id == 0x10d) invitation = 0;
        if (id == 0x130) vr = 0;
        if (id == 0xa8) {
            commerce = 0;
            user_data = 0;
            icon_position = 0;
            icon_visible = false;
        }
    }
    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& m, const cpu::Registers& r) {
        static_assert(std::endian::native == std::endian::little);
        const auto& [init, abort, status, result, term, size] = guest_ime_nids;
        const auto& [ci, co, cu, cr, ct, hide, show, layout] = guest_commerce_nids;
        const auto& [ii, io, iu, it, ir] = guest_invitation_nids;
        if (std::ranges::count(guest_vr_setup_nids, nid)) return vr_setup(nid, m, r.rdi);
        if (nid == layout) return 0; // Layout is ignored by the headless store icon.
        if (nid == size) return panel(m, r.rdx, r.rcx);
        if (nid == init) return ime_open(m, r.rdi, r.rsi);
        if (nid == abort) {
            if (!ime) return unused;
            if (ime != 1) return not_open;
            ime = end_status = 2;
            return 0;
        }
        if (nid == status) {
            // A status poll substitutes for a host cancellation event.
            if (ime == 1) { ime = 2; end_status = 1; }
            return ime;
        }
        if (nid == result) {
            if (r.rdi && !ime) return unused;
            if (ime != 2 || !write(m, r.rdi, std::array<uint32_t,4>{end_status})) return not_open;
            return 0;
        }
        if (nid == term) {
            if (!ime) return unused;
            reset(0x96);
            return 0;
        }
        if (nid == hide || nid == show) {
            icon_visible = nid == show;
            icon_position = icon_visible ? int32_t(r.rdi) : 0;
            return 0;
        }
        if (nid == ci || nid == ii) {
            auto& state = nid == ci ? commerce : invitation;
            if (state) return already;
            state = 1;
            return 0;
        }
        if (nid == co) return store_open(m, r.rdi);
        if (nid == cu) return commerce;
        if (nid == cr) {
            if (!r.rdi) return missing;
            if (!commerce) return uninitialized;
            if (commerce != 3) return unfinished;
            std::array<uint8_t,48> output{};
            if (!read(m, r.rdi, output)) return invalid;
            output[0] = 1;
            std::fill_n(output.begin()+1, 4, 0); // preserve padding at 5..7
            std::memcpy(output.data()+8, &user_data, 8);
            std::fill(output.begin()+16, output.end(), 0);
            return write(m, r.rdi, output) ? 1 : invalid;
        }
        // PlayerInvitationDialog.cpp:24-80 uses a one-byte placeholder.
        // No invite is sent and no nested pointer is followed.
        if (nid == io) {
            uint8_t byte{};
            if (!read(m, r.rdi, byte)) return missing;
            if (!invitation) return uninitialized;
            invitation = 2;
            return 0;
        }
        if (nid == iu) {
            if (invitation == 2) invitation = 3;
            return invitation;
        }
        if (nid == ir) {
            if (!invitation) return uninitialized;
            if (!r.rdi) return missing;
            if (invitation != 3) return unfinished;
            // A 40-byte result with no error, user canceled and zero reserved bytes.
            return write(m, r.rdi, std::array<uint32_t,10>{0, 1}) ? 0 : missing;
        }
        if (nid == ct || nid == it) {
            auto& state = nid == ct ? commerce : invitation;
            if (!state) return uninitialized;
            state = 0;
            if (nid == ct) user_data = 0;
            return 0;
        }
        throw std::runtime_error("unsupported_guest_dialog");
    }
};
}
