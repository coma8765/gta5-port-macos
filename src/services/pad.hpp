#pragma once

#include "services/libc_binding.hpp"

#include <stdexcept>

namespace ps5::services {
inline constexpr auto pad_init_nid = "hv1luiJrqQM";

inline bool pad_init_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libScePad.prx", pad_init_nid);
}

// One offline controller per session. Signature and success convention:
// boykopovar/AnyPS5@18251e626141b2f8d3b6e8459270738d8a61b1d1,
// core/libs/prx/libScePad/{include/Pad.hpp,Export.cpp}. Unsupported
// lifecycle transitions stop here without claiming platform error codes.
class Pad {
public:
    bool initialized() const { return initialized_; }

    uint32_t initialize() {
        if (initialized_) throw std::runtime_error("pad_already_initialized");
        initialized_ = true;
        return 0;
    }

private:
    bool initialized_{};
};
}
