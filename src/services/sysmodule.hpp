#pragma once

#include "services/libc_binding.hpp"

#include <cstdint>
#include <stdexcept>

namespace ps5::services {
inline constexpr auto sysmodule_load_nid = "g8cM39EUZ6o";
inline constexpr uint16_t ngs2_module_id = 0x000b;

inline bool sysmodule_load_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceSysmodule.prx", sysmodule_load_nid);
}

// Public module ID and counted load semantics:
// https://github.com/boykopovar/AnyPS5/blob/18251e626141b2f8d3b6e8459270738d8a61b1d1/docs/dev/debt/libSceSysmodule.md
// Only register this model alongside the session's built-in NGS2 query service.
// A load enables access to that service until session teardown. It starts
// neither a host audio device nor guest module constructors.
class Sysmodule {
    uint32_t ngs2_loads_{};

public:
    bool ngs2_loaded() const { return ngs2_loads_ != 0; }
    uint32_t ngs2_load_count() const { return ngs2_loads_; }

    uint32_t load(uint64_t id) {
        // Require the verified zero-extended public ID. Never truncate a
        // different or internal module ID to its low 16 bits.
        if (id != ngs2_module_id) throw std::runtime_error("unsupported_sysmodule_id");
        if (ngs2_loads_ == UINT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++ngs2_loads_;
        return 0;
    }
};
}
