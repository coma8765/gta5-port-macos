#pragma once
#include "runtime/dynamic_import.hpp"
#include "runtime/service_profile.hpp"
#include "runtime/thread_waits.hpp"
#include <unordered_map>

namespace ps5::runtime {
// Borrow only immutable session imports. Plugin bindings and live guest
// state must be resolved by the caller for every service.
class ServiceIndex {
    struct Entry {
        Trap trap;
        const DynamicImport* ordinary;
        const loader::Binding* startup;
    };
    std::unordered_map<uint64_t, Entry> entries;
    const Entry* selected{};
public:
    ServiceIndex() = default;
    ServiceIndex(const ServiceIndex&) = delete;
    ServiceIndex& operator=(const ServiceIndex&) = delete;
    ServiceIndex(std::span<const Trap> traps, const std::unordered_map<uint64_t, DynamicImport>& imports) {
        entries.reserve(traps.size());
        for (const auto trap : traps) {
            const auto it = imports.find(trap.pc);
            const auto* ordinary = it != imports.end() && it->second.ordinary ? &it->second : nullptr;
            // Match the linear scan's first entry even for malformed duplicates.
            entries.try_emplace(trap.pc, Entry{trap, ordinary, nullptr});
        }
    }
    void insert(Trap trap, const loader::Binding* startup = nullptr) {
        entries.try_emplace(trap.pc, Entry{trap, nullptr, startup});
    }
    void erase(uint64_t pc) {
        entries.erase(pc);
        selected = nullptr;
    }
    const Trap* find(uint64_t pc) {
        const auto it = entries.find(pc);
        selected = it == entries.end() ? nullptr : &it->second;
        return selected ? &selected->trap : nullptr;
    }
    const DynamicImport* ordinary() const { return selected ? selected->ordinary : nullptr; }
    template<class Targets>
    const loader::Binding* scoped(uint64_t pc, const Targets& startup, const Targets* plugin = nullptr) const {
        // A saved wait can resume without find(). Plugins can share the
        // same trap but must use their own caller's import namespace.
        if (!plugin && selected && selected->trap.pc == pc && selected->startup)
            return selected->startup;
        const auto& targets = plugin ? *plugin : startup;
        const auto it = targets.find(pc);
        return it == targets.end() ? nullptr : it->second;
    }
};

inline std::optional<ServiceIndex> configured_service_index(
    bool dynamic, bool fast, std::span<const Trap> traps,
    const std::unordered_map<uint64_t, DynamicImport>& imports) {
    if (!dynamic || !fast || !service_option("PS5_SERVICE_INDEX")) return std::nullopt;
    return std::optional<ServiceIndex>(std::in_place, traps, imports);
}
}
