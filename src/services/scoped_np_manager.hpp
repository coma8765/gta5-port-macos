#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs data/stubs/by_library/libSceNpManager.txt. RegisterStateCallbackA
// reports no callback slots in the offline provider. No guest call is queued.
inline constexpr std::array<std::string_view, 11> scoped_np_manager_nids{
    "3Zl8BePTh9Y", "GpLQDNKICac", "KfGZg2y73oM", "O80NrhUOPGY", "Oad3rvY-NJQ",
    "P6piso307SE", "S7QTn72PrDw", "VgYczPGB5ss", "XDncXQIJUSk", "rbknaUjpqWo", "qQJfO8HAiaY"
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

public:
    template<class A> void checkpoint(A& ar) { ar(live, async_live); }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto& [check_callback, create, reachable, check_premium, signed_up, notify,
                     remove, user_by_account, online_id, account_id, register_callback] = scoped_np_manager_nids;
        if (nid == register_callback) return r.rdi ? 0x8055001d : invalid;
        if (nid == check_callback) return 0; // No callback producers in this scope.
        if (nid == notify) return premium(memory, r.rdi, true);
        if (nid == signed_up) {
            const std::array<uint8_t, 1> no{};
            return r.rsi && memory.write(r.rsi, no) == cpu::CopyResult::ok ? 0 : invalid;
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
