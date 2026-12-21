#pragma once

#include "services/libc_binding.hpp"

#include <cstdint>
#include <stdexcept>

namespace ps5::services {
inline constexpr auto sysmodule_load_nid = "g8cM39EUZ6o";
// libSceSysmodule/ModuleTable.hpp:51,361 at AnyPS5 18251e626141b2f8d3b6e8459270738d8a61b1d1
// ModuleTable.hpp:146,366 in the same revision.
inline constexpr uint16_t uds_module_id = 261;
inline constexpr uint16_t save_dialog_module_id = 160;
inline constexpr uint16_t ngs2_module_id = 0x000b;

inline bool sysmodule_load_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceSysmodule.prx", sysmodule_load_nid);
}

// Public module ID and counted load semantics:
// https://github.com/boykopovar/AnyPS5/blob/18251e626141b2f8d3b6e8459270738d8a61b1d1/docs/dev/debt/libSceSysmodule.md
// Only register this model alongside the session's built-in NGS2, UDS and save dialog services.
// A load enables access to that service until session teardown. It starts
// neither a host audio device nor guest module constructors.
class Sysmodule {
    uint32_t ngs2_loads_{}, dialog_loads_{}, uds_loads_{};

public:
    template<class A> void checkpoint(A& ar) { ar(ngs2_loads_, dialog_loads_, uds_loads_); }

    bool uds_loaded() const { return uds_loads_ != 0; }
    uint32_t unload_uds() {
        if (!uds_loads_) return 0x805a1001u;
        --uds_loads_;
        return 0;
    }
    bool save_dialog_loaded() const { return dialog_loads_ != 0; }
    bool ngs2_loaded() const { return ngs2_loads_ != 0; }
    uint32_t ngs2_load_count() const { return ngs2_loads_; }

    uint32_t load(uint64_t id) {
        // Require the verified zero-extended public ID. Never truncate a
        // different or internal module ID to its low 16 bits.
        if (id != ngs2_module_id && id != save_dialog_module_id && id != uds_module_id)
            throw std::runtime_error("unsupported_sysmodule_id");
        auto& count = id == ngs2_module_id ? ngs2_loads_ : id == uds_module_id ? uds_loads_ : dialog_loads_;
        if (count == UINT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++count;
        return 0;
    }
};
}
