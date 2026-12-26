#pragma once

#include "profile.hpp"
#include <optional>

namespace ps5::runtime::live_profile {
// The scoped loader has already qualified the catalog and live slot.
// As for scoped_submit_packet, both importer-local indices use all 64
// characters. Validate both full identities for eager and PLT references.
inline bool scoped_driver_binding(const loader::Binding& b, uint64_t pc, std::string_view nid) {
    using namespace loader;
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    const auto matches = [&](const SymbolIdentity& id) {
        return id.module == "libSceAgcDriver.prx" && id.abi == 0x209 && id.version == "257/1" &&
               id.kind == SymbolKind::function && id.identifier == b.symbol;
    };
    return pc && pc != UINT64_MAX && b.target && !b.deferred && !b.addend &&
           (b.type == 1 || b.type == 6 || b.type == 7) && b.value == pc &&
           b.decision == BindingDecision::bound && b.selected &&
           b.selected->source == ProviderSource::runtime && b.selected->address == pc &&
           b.symbol.size() == 15 && nid.size() == 11 && b.symbol.starts_with(nid) &&
           b.symbol[11] == '#' && b.symbol[13] == '#' &&
           alphabet.find(b.symbol[12]) != alphabet.npos && alphabet.find(b.symbol[14]) != alphabet.npos &&
           matches(b.required) && matches(b.selected->identity);
}

// Resource registration and other ExtraDriver calls use progression traps.
inline std::optional<size_t> scoped_driver_progression_index(const loader::Binding& b, uint64_t pc) {
    if (pc < progression_base || (pc & 1)) return {};
    const auto index = (pc - progression_base) / 2;
    if (index >= services::progression_imports.size()) return {};
    const auto& entry = services::progression_imports[index];
    if (entry.group != services::ProviderGroup::driver || entry.module != "libSceAgcDriver.prx" ||
        !scoped_driver_binding(b, pc, entry.nid)) return {};
    return index;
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
