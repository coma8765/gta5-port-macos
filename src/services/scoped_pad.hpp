#pragma once

#include "services/pad.hpp"
#include "services/scoped_system_extra.hpp"
#include "services/scoped_user.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace ps5::services {
// ps5rs data/stubs/by_library/libScePad.txt. The original seven NIDs stay in pad.hpp.
inline constexpr std::array<std::string_view, 5> scoped_pad_nids{
    "6ncge5+l5Qs", "YndgXqQVV7c", "rIZnR6eSpvk", "2JgFB2n9oUM", "W2G-yoyMF5U"
};
inline constexpr std::array<std::string_view, 5> scoped_pad_extra_nids{
    "AcslpN1jHR8", "IHPqcbc0zCA", "r44mAxdSG+U", "clVvL4ZDntw", "vDLMoJLde8I"
};

// AnyPS5 7251c7a8 libScePad/{Export.cpp,src/PadState.cpp} and SceTypes.hpp.
// One session-local standard controller, at rest unless a source is bound.
class ScopedPad {
    static constexpr uint32_t invalid = 0x80920001, invalid_handle = 0x80920003,
                              already_open = 0x80920004, not_initialized = 0x80920005;
    // One offline user, so only the first special-device slot is needed.
    // This port is known while open but never has a connected input source.
    static constexpr uint32_t special_handle = 0x20;
    Pad pad;
    bool closed{}, special_open{};
    std::array<std::array<uint8_t, 56>, 2> triggers{};
    uint32_t vibration_mode{};
    // Persist the port settings across close/reopen. The virtual controller
    // supplies no inertial samples, so its rest pose is independent of them.
    bool angular_deadband{}, motion_enabled{true}, tilt_correction{true};

    uint32_t read_state(cpu::GuestMemory& memory, uint32_t handle, uint64_t address) const {
        auto data = pad.sample_data(handle);
        constexpr float one = 1.0f;
        std::memcpy(data.data() + 32, &one, 4); // ReadState reports acceleration.y in g
        if (!address || address > UINT64_MAX - (data.size() - 1) ||
            memory.write(address, data) != cpu::CopyResult::ok) return invalid;
        if (!pad.initialized()) return not_initialized;
        return known_handle(handle) ? 0 : invalid_handle;
    }

    uint32_t set_trigger(cpu::GuestMemory& memory, uint64_t address) {
        std::array<uint8_t, 120> data{};
        if (!address || address > UINT64_MAX - (data.size() - 1) ||
            memory.read(address, data) != cpu::CopyResult::ok || data[0] > 3) return invalid;
        auto pending = triggers;
        for (size_t i = 0; i < pending.size(); ++i) {
            if (!(data[0] & (1u << i))) continue;
            auto& command = pending[i];
            std::copy_n(data.begin() + 8 + i * command.size(), command.size(), command.begin());
            uint32_t mode{};
            std::memcpy(&mode, command.data(), sizeof(mode));
            if (mode > 6) return invalid;
        }
        triggers = pending;
        return 0;
    }

public:
    void bind(Pad::Source source) { pad.bind(std::move(source)); }
    bool initialized() const { return pad.initialized(); }
    bool connected(uint32_t handle) const { return pad.connected(handle); }
    bool known_handle(uint32_t handle) const {
        return connected(handle) || (handle == special_handle && special_open);
    }
    template<class A> void checkpoint(A& ar) {
        ar(pad, closed, triggers, vibration_mode, angular_deadband, motion_enabled, tilt_correction, special_open);
    }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto& [close, state, reset, trigger, mode] = scoped_pad_nids;
        // Multiple clients share a session. A repeated init keeps the open
        // ports and their pending input, while a duplicate open is an error.
        if (nid == pad_init_nid) return initialized() ? 0 : pad.initialize();
        if (nid == pad_open_nid) {
            if (r.rdi == ScopedUser::initial_user && r.rsi == 2 && !r.rcx) {
                if (!initialized()) return not_initialized;
                if (r.rdx) return 0x809b0003; // invalid port index
                if (special_open) return already_open;
                special_open = true;
                return special_handle;
            }
            if (r.rdi != ScopedUser::initial_user || r.rsi || r.rdx || r.rcx)
                throw std::runtime_error("unsupported_pad_configuration");
            if (!closed) return connected(1) ? already_open : pad.open(1, 0, 0, 0);
            closed = false;
            return 1;
        }
        const auto handle = uint32_t(r.rdi);
        const bool special = handle == special_handle;
        if (nid == state) return read_state(memory, handle, r.rsi);
        if (special) {
            if (!special_open) return invalid_handle;
            if (nid == pad_controller_information_nid)
                return scoped_io::put(memory, r.rsi, std::array<uint8_t, 28>{}) ? 0 : invalid;
            if (nid == pad_read_nid) {
                if (!uint32_t(r.rdx) || uint32_t(r.rdx) > 64) return invalid;
                const auto result = read_state(memory, handle, r.rsi);
                return result ? result : 1;
            }
            if (nid == pad_set_light_bar_nid || nid == pad_set_vibration_nid || nid == trigger)
                return r.rsi ? 0 : invalid;
            if (nid == pad_reset_light_bar_nid) return 0;
        }
        if (nid == pad_controller_information_nid) return pad.controller_information(memory, handle, r.rsi);
        if (nid == pad_read_nid) return pad.read(memory, handle, r.rsi, uint32_t(r.rdx));
        if (nid == pad_set_light_bar_nid) return pad.set_light_bar(memory, handle, r.rsi);
        if (nid == pad_reset_light_bar_nid) return pad.reset_light_bar(handle);
        if (nid == pad_set_vibration_nid) return pad.set_vibration(memory, handle, r.rsi);
        if (nid == mode) {
            if (!pad.initialized()) return not_initialized;
            const auto value = uint32_t(r.rsi);
            if (!value || value > INT32_MAX) return invalid;
            if (!known_handle(handle)) return invalid_handle;
            if (value > 5) return invalid;
            if (!special) vibration_mode = value;
            return 0;
        }
        if (nid != close && nid != reset && nid != trigger && !std::ranges::count(scoped_pad_extra_nids, nid))
            throw std::runtime_error("unsupported_pad_call");
        if (!known_handle(handle)) return invalid_handle;
        if (nid == trigger) return set_trigger(memory, r.rsi);
        const auto& [extended, parse, deadband, motion, tilt] = scoped_pad_extra_nids;
        if (nid == extended) {
            const std::array<int32_t, 5> info{special ? -1 : 0};
            return scoped_io::put(memory, r.rsi, info) ? 0 : invalid;
        }
        if (nid == parse) {
            uint8_t connected{};
            if (!r.rsi || !r.rdx) return invalid;
            if (!special && (r.rsi > UINT64_MAX - 76 ||
                !scoped_io::get(memory, r.rsi + 76, connected))) return invalid;
            std::array<uint8_t, 24> data{};
            data[4] = connected != 0;
            return scoped_io::put(memory, r.rdx, data) ? 0 : invalid;
        }
        if (special) {
            if (nid == close) special_open = false;
            return 0; // No hardware or shared settings on the disconnected port.
        }
        if (nid == deadband) angular_deadband = uint8_t(r.rsi) != 0;
        if (nid == motion) motion_enabled = uint8_t(r.rsi) != 0;
        if (nid == tilt) tilt_correction = uint8_t(r.rsi) != 0;
        // PortOf/KnownHandle use the ever-opened bit. Close permits another
        // open while the port stays known. At rest orientation is already identity.
        if (nid == close) closed = true;
        return 0;
    }
};
} // namespace ps5::services
