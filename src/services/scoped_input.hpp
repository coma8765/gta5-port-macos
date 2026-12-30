#pragma once

#include "services/scoped_system_extra.hpp"
#include <set>

namespace ps5::services {
// ps5rs 6122a08e libSceIme.txt and libSceRemoteplay.txt. Guest layouts and
// lifecycle rules follow AnyPS5 7251c7a8 SceTypes.hpp and each Export.cpp.
inline constexpr std::array<std::string_view, 2> scoped_keyboard_nids{"VkqLPArfFdc", "dKadqZFgKKQ"};
inline constexpr std::array<std::string_view, 3> scoped_remoteplay_nids{
    "k1SwgkMSOM8", "g3PNjYKWqnQ", "BOwybKVa3Do"
};

// Open/close are owned by Batch5. An open IME session in the offline
// profile has no physical keyboard and therefore no valid resource ID.
inline uint32_t scoped_keyboard(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                                const std::set<uint32_t>& keyboards) {
    constexpr uint32_t not_open = 0x80bc0002, disconnected = 0x80bc0004,
                       no_resource = 0x80bc0023, invalid_address = 0x80bc0031;
    const auto& [info, resources] = scoped_keyboard_nids;
    if (nid == info) {
        if (!r.rsi) return invalid_address;
        return keyboards.empty() ? not_open : no_resource;
    }
    if (nid != resources) throw std::runtime_error("unsupported_keyboard_call");
    const auto user = uint32_t(r.rdi);
    if (!keyboards.contains(user)) return not_open;
    // KeyboardResourceIdArray contains the caller's user ID and five IDs.
    return scoped_io::put(memory, r.rsi, std::array<uint32_t, 6>{user}) ? disconnected : invalid_address;
}

class ScopedRemoteplay {
    bool initialized{};
public:
    template<class A> void checkpoint(A& ar) { ar(initialized); }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        constexpr uint32_t invalid = 0x80fc0001, already = 0x80fc0003, not_initialized = 0x80fc0004;
        const auto& [init, status, terminate] = scoped_remoteplay_nids;
        if (nid == init) {
            if (initialized) return already;
            // The optional application heap is neither retained nor accessed.
            if (r.rdi && (r.rsi < 0x1800 || r.rdi > UINT64_MAX - (r.rsi - 1))) return invalid;
            initialized = true;
            return 0;
        }
        if (nid != status && nid != terminate) throw std::runtime_error("unsupported_remoteplay_call");
        if (!initialized) return not_initialized;
        if (nid == status) return scoped_io::put(memory, r.rsi, uint32_t{0}) ? 0 : invalid; // disconnected
        initialized = false;
        return 0;
    }
};
}
