#pragma once

#include "services/libc_binding.hpp"

#include <stdexcept>

namespace ps5::services {
inline constexpr auto pad_open_nid = "xk0AcarP3V4";
inline constexpr auto pad_init_nid = "hv1luiJrqQM";

inline bool pad_init_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libScePad.prx", pad_init_nid);
}

inline bool pad_open_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libScePad.prx", pad_open_nid);
}

// One offline controller per session. Signature and success convention:
// boykopovar/AnyPS5@18251e626141b2f8d3b6e8459270738d8a61b1d1,
// core/libs/prx/libScePad/{include/Pad.hpp,Export.cpp}. Unsupported
// lifecycle transitions stop here without claiming platform error codes.
class Pad {
public:
    bool initialized() const { return state_ != State::fresh; }

    uint32_t initialize() {
        if (initialized()) throw std::runtime_error("pad_already_initialized");
        state_ = State::ready;
        return 0;
    }

    // Virtual user 1 owns the only standard port. Handle 1 is local to
    // this model. A non-null optional parameter is never dereferenced.
    uint32_t open(uint64_t user, uint64_t type, uint64_t index, uint64_t param) {
        if (!initialized()) throw std::runtime_error("pad_not_initialized");
        if (user != 1 || type || index || param)
            throw std::runtime_error("unsupported_pad_configuration");
        if (state_ == State::open) throw std::runtime_error("pad_already_open");
        state_ = State::open;
        return primary_handle;
    }

    bool connected(uint64_t handle) const {
        return handle == primary_handle && state_ == State::open;
    }

private:
    static constexpr uint32_t primary_handle = 1;
    enum class State { fresh, ready, open };
    State state_{State::fresh};
};
}
