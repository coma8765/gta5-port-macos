#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <array>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e libSceNpGameIntent.txt, ReceiveIntent and Terminate.
inline constexpr std::array<std::string_view, 2> extra_intent_nids{"jEIXUAr9XE8", "0HBYxYAjmf0"};
inline constexpr auto game_intent_nid = "m87BHxt-H60";

inline bool game_intent_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNpGameIntent.prx", game_intent_nid);
}

// Offline, session-local intent queue (always empty). Unknown parameter shapes and
// repeated calls stop execution without inventing platform error codes.
class GameIntent {
    bool initialized{};
public:
    bool is_initialized() const { return initialized; }
    template<class A> void checkpoint(A& ar) { ar(initialized); }

    uint32_t call(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        if (nid == extra_intent_nids[1]) {
            initialized = false;
            return 0;
        }
        if (nid != extra_intent_nids[0]) throw std::runtime_error("unsupported_game_intent_call");
        if (!initialized) return 0x80553802;
        // AnyPS5 7251c7a8 core/libs/SceTypes.hpp:1593-1610 and
        // prx/libSceNpGameIntent/Export.cpp::sceNpGameIntentReceiveIntent.
        // 0x4140 is the required size field. The copied struct has only
        // 1376 bytes, including the 1031-byte intent_data and tail padding.
        constexpr uint32_t invalid = 0x80553804;
        std::array<uint8_t, 1376> info{};
        if (!r.rdi || r.rdi > UINT64_MAX - (info.size() - 1) ||
            memory.read(r.rdi, info) != cpu::CopyResult::ok) return invalid;
        uint64_t declared{};
        std::memcpy(&declared, info.data(), sizeof(declared));
        if (declared != 0x4140) return invalid;
        std::memset(info.data() + 8, 0xff, 4); // invalid user ID
        std::memset(info.data() + 12, 0, 64);
        std::memset(info.data() + 12 + 64 + 7 + 256, 0, 1024 + 7);
        if (memory.write(r.rdi, info) != cpu::CopyResult::ok) return invalid;
        return 0x80553806; // no pending intent
    }

    uint32_t initialize(cpu::GuestMemory& memory, uint64_t parameter) {
        if (initialized) throw std::runtime_error("game_intent_already_initialized");
        if (!parameter) return 0x80553804;
        std::array<uint8_t, 40> record{}, expected{};
        expected.front() = expected.size();
        if (memory.read(parameter, record) != cpu::CopyResult::ok)
            throw std::runtime_error("game_intent_unreadable");
        if (record != expected) throw std::runtime_error("unsupported_game_intent_parameters");
        initialized = true;
        return 0;
    }
};
}
