#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

namespace ps5::services {
inline constexpr auto game_intent_nid = "m87BHxt-H60";

inline bool game_intent_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNpGameIntent.prx", game_intent_nid);
}

// Offline, session-local initialization only. Unknown parameter shapes and
// repeated calls stop execution without inventing platform error codes.
class GameIntent {
    bool initialized{};
public:
    template<class A> void checkpoint(A& ar) { ar(initialized); }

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
