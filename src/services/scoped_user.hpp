#pragma once

#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// libSceUserService.txt: Initialize, GetInitialUser, GetLoginUserIdList,
// GetUserName, GetEvent, Terminate, GetGamePresets.
inline constexpr std::array<std::string_view, 7> scoped_user_nids{
    "j3YMu1MVNNo", "CdWp0oHWGr0", "fPhymKNvK-A", "1xxcMiGu2fo",
    "yH17Q6NWtVg", "bwFjS+bX9mA", "-sD02mFDBh4"
};

// AnyPS5 7251c7a8 core/libs/prx/libSceUserService/{UserService.hpp,
// Export.cpp:378-498,514-565} and core/libs/SceTypes.hpp:2270-2289.
// One offline profile is connected. Only the login list and event queue
// depend on initialization. All guest threads share this session's queue.
class ScopedUser {
    static constexpr uint32_t not_initialized = 0x80960002, already_initialized = 0x80960003,
        invalid = 0x80960005, no_event = 0x80960007, not_logged_in = 0x80960009,
        too_short = 0x8096000a, unknown_user = 0x80960105;
    bool initialized{}, login_pending{};

public:
    template<class A> void checkpoint(A& ar) { ar(initialized, login_pending); }

    static constexpr uint32_t initial_user = 0x10000000;
    // AnyPS5 7251c7a8 libSceUserService/Export.cpp:360-374. The connected
    // offline profile reports the unrestricted sentinel.
    static constexpr uint32_t age_level = UINT32_MAX;

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        static_assert(std::endian::native == std::endian::little);
        const auto& [init, initial, list, name, event, terminate, presets] = scoped_user_nids;
        auto put = [&](uint64_t address, const auto& value) {
            return address && address <= UINT64_MAX - (sizeof(value) - 1) &&
                memory.write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value)) == cpu::CopyResult::ok;
        };
        if (nid == init) {
            if (r.rdi) {
                std::array<uint8_t, 4> bytes{};
                if (r.rdi > UINT64_MAX - 3 || memory.read(r.rdi, bytes) != cpu::CopyResult::ok) return invalid;
                const auto priority = std::bit_cast<int32_t>(bytes);
                if (priority < 0x100 || priority > 0x2ff) return invalid;
            }
            if (initialized) return already_initialized;
            initialized = login_pending = true;
            return 0;
        }
        if (nid == initial) return put(r.rdi, initial_user) ? 0 : invalid;
        if (nid == list) {
            if (!initialized) return not_initialized;
            constexpr std::array<uint32_t, 4> users{initial_user, UINT32_MAX, UINT32_MAX, UINT32_MAX};
            return put(r.rdi, users) ? 0 : invalid;
        }
        if (nid == name) {
            if (!r.rsi) return invalid;
            constexpr std::array<std::string_view, 4> names{"Player", "Player2", "Player3", "Player4"};
            const auto index = uint32_t(r.rdi) - initial_user;
            if (index >= names.size()) return unknown_user;
            // Bound this scoped service to one atomic, zero-padded guest copy.
            constexpr uint64_t limit = 4096;
            if (!r.rdx) return too_short;
            if (r.rdx > limit || r.rsi > UINT64_MAX - (r.rdx - 1)) return invalid;
            std::array<uint8_t, limit> output{};
            if (r.rdx >= 17) std::ranges::copy(names[index], output.begin());
            if (memory.write(r.rsi, std::span{output}.first(r.rdx)) != cpu::CopyResult::ok) return invalid;
            return r.rdx < 17 ? too_short : 0;
        }
        if (nid == event) {
            if (!initialized) return not_initialized;
            if (!r.rdi) return invalid;
            if (!login_pending) return no_event;
            // Upstream takes the unsupported path on a failed non-null event copy.
            if (!put(r.rdi, std::array<uint32_t, 2>{0, initial_user}))
                throw std::runtime_error("scoped_user_event_write_denied");
            login_pending = false;
            return 0;
        }
        if (nid == terminate) {
            if (!initialized) return not_initialized;
            initialized = login_pending = false;
            return 0;
        }
        if (nid == presets) {
            if (!r.rsi) return invalid;
            if (uint32_t(r.rdi) != initial_user) return not_logged_in;
            return put(r.rsi, std::array<uint8_t, 40>{}) ? 0 : invalid;
        }
        throw std::runtime_error("unsupported_scoped_user");
    }
};
}
