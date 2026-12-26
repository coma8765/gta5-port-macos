#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

namespace ps5::services {
// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libSceAgc.txt#L19-L46
inline constexpr auto agc_init_nid = "23LRUSvYu1M";
inline constexpr auto agc_trinity_nid = "BfBDZGbti7A";

inline bool agc_init_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceAgc.prx", agc_init_nid);
}

inline bool agc_trinity_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceAgc.prx", agc_trinity_nid);
}

class Agc {
    bool initialized_{};

public:
    template<class A> void checkpoint(A& ar) { ar(initialized_); }

    bool initialized() const { return initialized_; }

    // The raw NID and named sceAgcInit resolved to distinct entry points.
    // For this 32-byte state, version 13 passed twice without changing it.
    // https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/src/probe/sections/agc.c#L26371-L26445
    // https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261013-172400.log#L14272-L14305
    uint32_t initialize(cpu::GuestMemory& memory, uint64_t address, uint64_t version) {
        if (version != 13) throw std::runtime_error("unsupported_agc_version");
        std::array<uint8_t, 32> state{};
        if (!address || memory.read(address, state) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_state_unreadable");
        constexpr std::array<uint8_t, 32> expected{0, 0, 0, 0, 1};
        if (state != expected) throw std::runtime_error("unsupported_agc_state");
        initialized_ = true;
        return 0;
    }

    // AnyPS5 7251c7a8 libSceAgc/DcbState/src/Init.cpp:19 and tests/Commands.cpp:1346-55
    // exercise the legacy entry with sentinel addresses and nonzero state.
    // It forwards only the version. Never dereference the ignored pointer.
    uint32_t initialize_legacy(uint64_t version) {
        if (version != 13) throw std::runtime_error("unsupported_agc_version");
        initialized_ = true;
        return 0;
    }

    // sceAgcGetIsTrinityMode on the base console profile.
    // https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/src/probe/sections/agc.c#L3451-L3460
    // https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261013-172400.log#L19355-L19356
    uint32_t trinity(cpu::GuestMemory& memory, uint64_t output) const {
        if (!initialized_) throw std::runtime_error("agc_not_initialized");
        if (!output || memory.write(output, std::array<uint8_t, 1>{}) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_mode_unwritable");
        return 0;
    }
};
}
