#pragma once
#include "services/progression.hpp"

namespace ps5::runtime {
// Per-session state for services shared by both launchers. Existing save and
// intent state is borrowed from the caller, including across scoped restores.
class AdditionalServices {
    ExtraAgc commands;
    services::ExtraDriver driver;
public:
    template<class A> void checkpoint(A& ar) { ar(commands, driver); }

    uint64_t call(const services::ProgressionImport& entry, cpu::Engine& engine,
                  unsigned thread, const cpu::Registers& r, bool video_registered,
                  services::GameIntent& intent, services::ExtraSave& save,
                  bool initialized = false, bool dialog = false, uint64_t stdout_address = 0) {
        using G = services::ProviderGroup;
        auto& memory = engine.memory();
        switch (entry.group) {
        case G::driver: return driver.call(entry.nid, memory, r);
        case G::agc: return commands.call(entry.nid, engine, r, driver.registered(uint32_t(r.rsi)), video_registered);
        case G::terminal: services::terminal_call(entry.nid, memory, r);
        case G::libc: return services::extra_libc(entry.nid, memory, r, stdout_address);
        case G::intent: return intent.call(entry.nid, memory, r);
        case G::save: return save.call(entry.nid, memory, r, initialized, dialog);
        case G::gs: {
            const bool use_factor = entry.nid == services::gs_query_nids[1] &&
                uint32_t(r.rdx) && uint32_t(r.rdx) != UINT32_MAX;
            return services::gs_query(entry.nid, memory, r, use_factor ? engine.scalar_args(thread)[0] : 0.f);
        }
        default: throw std::runtime_error("unexpected_progression_group");
        }
    }
};
}
