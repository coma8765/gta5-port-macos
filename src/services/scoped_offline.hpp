#pragma once
#include "services/extra_save.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e libSceShare and libSceSaveData. AnyPS5 7251c7a8
// libSceSysmodule/ModuleTable.hpp and libSceShare/Export.cpp.
inline constexpr uint16_t share_module_id = 0x10f;
inline constexpr std::array<std::string_view, 4> scoped_share_nids{
    "nBDD66kiFW8", "0IL1keINExQ", "5wjxESwX68I", "YBiIdcDPrxs"
};
inline constexpr std::array<std::string_view, 3> scoped_save_nids{
    "TywrFKCoLGY", "gjRZNnw0JPE", "yKDy8S5yLA0"
};

class ScopedOffline {
    friend struct Batch6;
    uint32_t loads{};
public:
    ExtraSave extra_save;
    template<class A> void checkpoint(A& ar) { ar(loads); extra_save.checkpoint(ar); }

    bool share_loaded() const { return loads != 0; }
    uint32_t unload_share() {
        if (!loads) return 0x805a1001u;
        --loads;
        return 0;
    }
    uint32_t load_share() {
        if (loads == UINT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++loads;
        return 0;
    }
    uint32_t share(std::string_view nid) const {
        if (!loads) throw std::runtime_error("share_not_loaded");
        for (auto id : scoped_share_nids)
            if (nid == id) return 0; // No capture device, sharing or host UI.
        throw std::runtime_error("unsupported_share_call");
    }
    uint32_t mount(cpu::GuestMemory& memory, const cpu::Registers& r) {
        return extra_save.mount(memory, r);
    }
    uint32_t unmount(cpu::GuestMemory& memory, const cpu::Registers& r) {
        return extra_save.unmount(memory, r);
    }

    uint32_t save(std::string_view nid) {
        const auto& [init, create, term] = scoped_save_nids;
        if (nid == init) return extra_save.initialize();
        if (nid == term) return extra_save.terminate();
        if (nid == create) return extra_save.create();
        throw std::runtime_error("unsupported_save_call");
    }
};
}
