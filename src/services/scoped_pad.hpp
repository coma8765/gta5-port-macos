#pragma once

#include "services/pad.hpp"
#include "services/scoped_user.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs data/stubs/by_library/libScePad.txt. The original seven NIDs stay in pad.hpp.
inline constexpr std::array<std::string_view, 5> scoped_pad_nids{
    "6ncge5+l5Qs", "YndgXqQVV7c", "rIZnR6eSpvk", "2JgFB2n9oUM", "W2G-yoyMF5U"
};

// AnyPS5 7251c7a8 libScePad/{Export.cpp,src/PadState.cpp} and SceTypes.hpp.
// One session-local standard controller, at rest, with no host device access.
class ScopedPad {
    static constexpr uint32_t invalid = 0x80920001, invalid_handle = 0x80920003,
                              not_initialized = 0x80920005;
    Pad pad;
    bool closed{};
    std::array<std::array<uint8_t, 56>, 2> triggers{};
    uint32_t vibration_mode{};

    uint32_t read_state(cpu::GuestMemory& memory, uint32_t handle, uint64_t address) const {
        // ReadState publishes a disconnected default even on a bad handle.
        // Use one checked copy for either outcome. No elapsed time is simulated.
        std::array<uint8_t, 120> data{};
        std::fill_n(data.begin() + 4, 4, 128);
        constexpr float one = 1.0f;
        std::memcpy(data.data() + 24, &one, 4); // orientation.w
        std::memcpy(data.data() + 32, &one, 4); // acceleration.y in g
        if (pad.connected(handle)) data[76] = data[104] = 1;
        if (!address || address > UINT64_MAX - (data.size() - 1) ||
            memory.write(address, data) != cpu::CopyResult::ok) return invalid;
        if (!pad.initialized()) return not_initialized;
        return pad.connected(handle) ? 0 : invalid_handle;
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
    bool initialized() const { return pad.initialized(); }
    bool known_handle(uint32_t handle) const { return pad.connected(handle); }
    template<class A> void checkpoint(A& ar) { ar(pad, closed, triggers, vibration_mode); }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto& [close, state, reset, trigger, mode] = scoped_pad_nids;
        if (nid == pad_init_nid) return pad.initialize();
        if (nid == pad_open_nid) {
            if (r.rdi != ScopedUser::initial_user || r.rsi || r.rdx || r.rcx)
                throw std::runtime_error("unsupported_pad_configuration");
            if (!closed) return pad.open(1, 0, 0, 0);
            closed = false;
            return 1;
        }
        const auto handle = uint32_t(r.rdi);
        if (nid == pad_controller_information_nid) return pad.controller_information(memory, handle, r.rsi);
        if (nid == pad_read_nid) return pad.read(memory, handle, r.rsi, uint32_t(r.rdx));
        if (nid == pad_set_light_bar_nid) return pad.set_light_bar(memory, handle, r.rsi);
        if (nid == pad_reset_light_bar_nid) return pad.reset_light_bar(handle);
        if (nid == pad_set_vibration_nid) return pad.set_vibration(memory, handle, r.rsi);
        if (nid == state) return read_state(memory, handle, r.rsi);
        if (nid == mode) {
            if (!pad.initialized()) return not_initialized;
            const auto value = uint32_t(r.rsi);
            if (!value || value > INT32_MAX) return invalid;
            if (!pad.connected(handle)) return invalid_handle;
            if (value > 5) return invalid;
            vibration_mode = value;
            return 0;
        }
        if (nid != close && nid != reset && nid != trigger)
            throw std::runtime_error("unsupported_pad_call");
        if (!pad.connected(handle)) return invalid_handle;
        if (nid == trigger) return set_trigger(memory, r.rsi);
        // PortOf/KnownHandle use the ever-opened bit. Close permits another
        // open while the port stays known. At rest orientation is already identity.
        if (nid == close) closed = true;
        return 0;
    }
};
} // namespace ps5::services
