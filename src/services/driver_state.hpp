#pragma once

#include "services/registration.hpp"

namespace ps5::services {
inline constexpr auto register_owner_nid = "X-Nm5KLREeg";
inline bool register_owner_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceAgcDriver.prx", register_owner_nid);
}

inline constexpr auto default_owner_nid = "F0ZXt5q0ZTA";

inline constexpr auto max_name_length_nid = "uJziRsODk1c";

inline bool max_name_length_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceAgcDriver.prx", max_name_length_nid);
}

inline bool default_owner_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceAgcDriver.prx", default_owner_nid);
}

// sceAgcDriverGetDefaultOwner and sceAgcDriverGetResourceRegistrationMaxNameLength
// both take an output uint32_t*. The hardware census found
// registration unavailable with the original output intact. Restrict this
// profile to a checked guest word and leave its value untouched.
// https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261013-172400.log#L25922-L25948
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceAgcDriver/Resource/src/Registration.cpp#L95-L103
namespace detail {
inline uint32_t unavailable_driver_word(cpu::GuestMemory& memory, uint64_t output, const char* error) {
    std::array<uint8_t, 4> word{};
    if (!output || output % 4 || memory.read(output, word) != cpu::CopyResult::ok)
        throw std::runtime_error(error);
    return registration_unavailable;
}
}

// Resource registration is disabled. Leave the output intact and do not
// consume the optional name. obSCEne de5efc406319ade18df00654025494804405a7fb
// reports/hardware/report-20261013-172400.log:23435-23437.
inline uint32_t register_owner(cpu::GuestMemory& memory, uint64_t output) {
    return detail::unavailable_driver_word(memory, output, "invalid_register_owner_output");
}

inline uint32_t default_owner(cpu::GuestMemory& memory, uint64_t output) {
    return detail::unavailable_driver_word(memory, output, "invalid_default_owner_output");
}

inline uint32_t max_name_length(cpu::GuestMemory& memory, uint64_t output) {
    return detail::unavailable_driver_word(memory, output, "invalid_max_name_length_output");
}
}
