#pragma once

#include "services/registration.hpp"

namespace ps5::services {
inline constexpr auto default_owner_nid = "F0ZXt5q0ZTA";

inline bool default_owner_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceAgcDriver.prx", default_owner_nid);
}

// sceAgcDriverGetDefaultOwner(uint32_t*). The hardware census found
// registration unavailable with the original output intact. Restrict this
// profile to a checked guest word and never publish a synthetic owner.
// https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261013-172400.log#L25922-L25934
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceAgcDriver/Resource/src/Registration.cpp#L95-L98
inline uint32_t default_owner(cpu::GuestMemory& memory, uint64_t output) {
    std::array<uint8_t, 4> word{};
    if (!output || output % 4 || memory.read(output, word) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_default_owner_output");
    return registration_unavailable;
}
}
