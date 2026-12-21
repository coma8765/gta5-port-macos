#pragma once
#include "runtime/dynamic_import.hpp"
#include "runtime/session.hpp"
#include "runtime/service_profile.hpp"

namespace ps5::runtime {
// The immutable allowlist and import table share the dispatch lifetime.
// Cache only the binding decision. Slot, CALL, stub and return checks stay live.
class ServiceIndex {
    struct Entry {
        Trap trap;
        const DynamicImport* ordinary;
    };
    std::unordered_map<uint64_t, Entry> entries;
    const DynamicImport* selected{};
public:
    ServiceIndex(std::span<const Trap> traps, const std::unordered_map<uint64_t, DynamicImport>& imports) {
        entries.reserve(traps.size());
        for (const auto trap : traps) {
            const auto it = imports.find(trap.pc);
            const auto* ordinary = it != imports.end() && it->second.ordinary ? &it->second : nullptr;
            // Match the linear scan's first entry even for malformed duplicates.
            entries.try_emplace(trap.pc, Entry{trap, ordinary});
        }
    }
    const Trap* find(uint64_t pc) {
        const auto it = entries.find(pc);
        selected = it == entries.end() ? nullptr : it->second.ordinary;
        return it == entries.end() ? nullptr : &it->second.trap;
    }
    const DynamicImport* ordinary() const { return selected; }
};

inline std::optional<ServiceIndex> configured_service_index(
    bool dynamic, bool fast, std::span<const Trap> traps,
    const std::unordered_map<uint64_t, DynamicImport>& imports) {
    if (!dynamic || !fast || !service_option("PS5_SERVICE_INDEX")) return std::nullopt;
    return std::optional<ServiceIndex>(std::in_place, traps, imports);
}
}
