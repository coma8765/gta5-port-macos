#pragma once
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
    uint32_t loads{}, initializations{}, next_transaction{1};
public:
    template<class A> void checkpoint(A& ar) { ar(loads, initializations, next_transaction); }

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
    // libSceSaveData.native/Export.cpp. Empty session with no mounts,
    // event handlers, pending publication or persistent save storage.
    uint32_t save(std::string_view nid) {
        const auto& [init, create, term] = scoped_save_nids;
        if (nid == init) {
            if (initializations == UINT32_MAX) throw std::runtime_error("save_initialization_limit");
            ++initializations;
            return 0;
        }
        if (nid != create && nid != term) throw std::runtime_error("unsupported_save_call");
        if (!initializations) return uint32_t(-2137063423);
        if (nid == term) {
            --initializations;
            return 0;
        }
        if (next_transaction > INT32_MAX) throw std::runtime_error("save_transaction_limit");
        return next_transaction++;
    }
};
}
