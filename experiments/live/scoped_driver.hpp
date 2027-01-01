#pragma once

#include "profile.hpp"
#include "services/libc_binding.hpp"
#include <optional>

namespace ps5::runtime::live_profile {
// The scoped loader has already qualified the catalog and live slot.
// As for scoped_submit_packet, both importer-local indices use all 64
// characters. Validate both full identities for eager and PLT references.
inline bool scoped_driver_binding(const loader::Binding& b, uint64_t pc, std::string_view nid) {
    return pc && pc != UINT64_MAX && b.target &&
           services::resolved_function_binding(b, pc, "libSceAgcDriver.prx", nid);
}

// Primary driver adapters share the unavailable-registration profile with
// ExtraDriver. No owner handles or guest name pointers survive a call.
inline std::optional<uint32_t> scoped_driver_registration(const loader::Binding& binding, uint64_t pc,
                                                          cpu::GuestMemory& memory, const cpu::Registers& r) {
    if (pc == user_trap + 216 && scoped_driver_binding(binding, pc, services::register_owner_nid))
        return services::register_owner(memory, r.rdi);
    if (pc == user_trap + 82 && scoped_driver_binding(binding, pc, services::default_owner_nid))
        return services::default_owner(memory, r.rdi);
    if (pc == user_trap + 84 && scoped_driver_binding(binding, pc, services::max_name_length_nid))
        return services::max_name_length(memory, r.rdi);
    if (pc == user_trap + 74 && scoped_driver_binding(binding, pc, services::registration_query_nid))
        return services::registration_query(memory, r.rdi, r.rsi, r.rdx);
    return std::nullopt;
}
} // namespace ps5::runtime::live_profile
