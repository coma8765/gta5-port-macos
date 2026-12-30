#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs data/stubs/by_library/libSceNpManager.txt
inline constexpr std::array<std::string_view, 13> scoped_np_manager_nids{
    "3Zl8BePTh9Y", "GpLQDNKICac", "KfGZg2y73oM", "O80NrhUOPGY", "Oad3rvY-NJQ",
    "P6piso307SE", "S7QTn72PrDw", "VgYczPGB5ss", "XDncXQIJUSk", "rbknaUjpqWo", "qQJfO8HAiaY", "cRILAEvn+9M",
    "e-ZuhGEoeC4" // sceNpGetNpReachabilityState
};

// AnyPS5 7251c7a8 libSceNpManager/Export.cpp, signed-out synchronous
// requests only. No network operations, account IDs or entitlement grants.
class ScopedNpManager {
    friend struct Batch6;
    static constexpr uint32_t invalid = 0x80550003, signed_out = 0x80550006,
                              invalid_size = 0x80550011, limit = 0x80550013,
                              not_found = 0x80550014, first_id = 0x20000001;
    uint32_t live{}, async_live{};

    static uint32_t premium(cpu::GuestMemory& memory, uint64_t address, bool notification) {
        static_assert(std::endian::native == std::endian::little);
        // Check the size field before requiring the entire guest structure.
        std::array<uint8_t, 8> size{};
        if (!address || address > UINT64_MAX - 7 ||
            memory.read(address, size) != cpu::CopyResult::ok) return invalid;
        std::array<uint8_t, 0x38> bytes{};
        if (std::bit_cast<uint64_t>(size) != bytes.size()) return invalid_size;
        if (address > UINT64_MAX - (bytes.size() - 1) ||
            memory.read(address, bytes) != cpu::CopyResult::ok) return invalid;
        const auto fields = std::bit_cast<std::array<uint64_t, 7>>(bytes);
        if (fields[0] != bytes.size()) return invalid_size;
        // The upper half of the user ID slot is padding. Only notifications
        // accept realtime multiplayer properties in the first reserved word.
        if (uint32_t(fields[1]) == UINT32_MAX || fields[2] != 1 ||
            fields[3] > (notification ? 3u : 0u) || fields[4] || fields[5] || fields[6])
            return invalid;
        return 0;
    }

    // AnyPS5 b107efc6 libSceNpManager/Export.cpp. A poll claims state
    // notifications in slot order before entering any guest code. Reachability
    // is sampled afterwards, so a state callback can cancel or register it.
    struct Slot {
        uint64_t target{}, user{};
        bool pending{};
    };
    std::array<Slot, 8> states{};
    Slot reachability{};
    static constexpr uint32_t duplicate = 0x80550008, absent = 0x80550009;

    uint32_t register_state(uint64_t target, uint64_t user) {
        if (!target) return invalid;
        for (auto& slot : states)
            if (slot.target == target) return duplicate;
        for (unsigned i = 0; i < states.size(); ++i) {
            if (states[i].target) continue;
            states[i] = {target, user, true};
            return i + 1;
        }
        return 0x8055001d;
    }
    uint32_t remove_state(uint32_t id) {
        if (id - 1 >= states.size()) return 0x80550015;
        if (!states[id - 1].target) return absent;
        states[id - 1] = {};
        return 0;
    }
    uint32_t register_reachability(uint64_t target, uint64_t user) {
        if (!target) return invalid;
        if (reachability.target) return duplicate;
        reachability = {target, user, true};
        return 0;
    }

public:
    struct Event {
        uint64_t target{}, user{};
        uint32_t state{};
    };
    struct Poll {
        std::array<Event, 8> events{};
        unsigned index{}, count{};
        bool checked_reachability{};

        Event next(ScopedNpManager& manager) {
            if (index < count) return events[index++];
            if (!checked_reachability) {
                checked_reachability = true;
                auto& slot = manager.reachability;
                if (slot.pending) {
                    slot.pending = false;
                    return {slot.target, slot.user, 0}; // unavailable
                }
            }
            return {};
        }
    };
    Poll poll() {
        Poll result;
        for (auto& slot : states) {
            if (!slot.pending) continue;
            slot.pending = false;
            result.events[result.count++] = {slot.target, slot.user, 1}; // signed out
        }
        return result;
    }
    template<class A> void checkpoint(A& ar) {
        ar(live, async_live);
        for (auto& slot : states) ar(slot.target, slot.user, slot.pending);
        ar(reachability.target, reachability.user, reachability.pending);
    }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto& [check_callback, create, reachable, check_premium, signed_up, notify,
                     remove, user_by_account, online_id, account_id, register_callback, remove_reach,
                     reachability_state] = scoped_np_manager_nids;
        if (nid == register_callback) return register_state(r.rdi, r.rsi);
        if (nid == remove_reach) {
            if (!reachability.target) return absent;
            reachability = {};
            return 0;
        }
        if (nid == check_callback) return 0; // Guest delivery runs in the live dispatcher.
        if (nid == notify) return premium(memory, r.rdi, true);
        if (nid == signed_up || nid == reachability_state) {
            // Export.cpp:1240. Unavailable is a 32-bit enum, signed-up is a byte.
            const std::array<uint8_t, 4> zero{};
            const auto size = nid == signed_up ? 1u : 4u;
            return r.rsi && r.rsi <= UINT64_MAX - (size - 1) &&
                   memory.write(r.rsi, std::span(zero).first(size)) == cpu::CopyResult::ok ? 0 : invalid;
        }
        if (nid == user_by_account) return r.rdi && r.rsi ? signed_out : invalid;
        const auto id = uint32_t(r.rdi);
        if (nid == online_id || nid == account_id)
            return id == UINT32_MAX || !r.rsi ? invalid : signed_out;
        if (nid == create) {
            if (live == UINT32_MAX) return limit;
            const auto slot = uint32_t(std::countr_one(live));
            live |= 1u << slot;
            return first_id + slot;
        }
        if (nid != reachable && nid != check_premium && nid != remove)
            throw std::runtime_error("unsupported_np_manager_call");
        if (!id || (nid == reachable && uint32_t(r.rsi) == UINT32_MAX)) return invalid;
        if (nid == check_premium) {
            if (!r.rdx) return invalid;
            if (const auto error = premium(memory, r.rsi, false)) return error;
        }
        if (id > INT32_MAX) return invalid;
        const auto slot = id - first_id;
        if (slot >= 32 || !(live & (1u << slot))) return not_found;
        if (nid != remove) return signed_out;
        live &= ~(1u << slot);
        async_live &= ~(1u << slot);
        return 0;
    }
};
} // namespace ps5::services
