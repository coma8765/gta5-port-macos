#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

namespace ps5::services {
// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libSceAgcDriver.txt#L19
inline constexpr auto registration_query_nid = "AOLcoIkQDgM";
inline constexpr uint32_t registration_unavailable = 0x8a6c9018u;

inline bool registration_query_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceAgcDriver.prx", registration_query_nid);
}

// sceAgcDriverQueryResourceRegistrationUserMemoryRequirements. A PS5 probe
// reports a zeroed uint64_t and unavailable status. Its declaration uses
// only RDI. RSI and RDX constrain this caller without assuming count semantics.
// https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/src/probe/sections/agc.c#L22238-L22259
// https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261013-172400.log#L23428-L23439
inline uint32_t registration_query(cpu::GuestMemory& memory, uint64_t output,
                                   uint64_t rsi, uint64_t rdx) {
    if (rsi != 128 || rdx != 64)
        throw std::runtime_error("unsupported_registration_query");
    if (!output || output % 8 || memory.write(output, std::array<uint8_t, 8>{}) != cpu::CopyResult::ok)
        throw std::runtime_error("registration_output_unwritable");
    return registration_unavailable;
}
}
