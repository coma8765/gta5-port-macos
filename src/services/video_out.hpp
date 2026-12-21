#pragma once

#include "services/libc_binding.hpp"

#include <optional>
#include <stdexcept>

namespace ps5::services {
inline constexpr auto video_out_open_nid = "Up36PTk687E";

inline bool video_out_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceVideoOut.prx", video_out_open_nid);
}

// This offline profile owns a single virtual output. The handle is a
// one-based index in this session, never a native display or window.
class VideoOut {
public:
    template<class A> void checkpoint(A& ar) { ar(primary); }

    struct Port {
        uint32_t user, bus, index;
    };

    uint32_t open(uint64_t user, uint64_t bus, uint64_t index, uint64_t param) {
        if (user != 255 || bus || index || param)
            throw std::runtime_error("unsupported_video_out_configuration");
        if (primary) throw std::runtime_error("video_out_already_open");
        primary = Port{255, 0, 0};
        return primary_handle;
    }

    const Port* lookup(uint32_t handle) const {
        return handle == primary_handle && primary ? &*primary : nullptr;
    }

private:
    static constexpr uint32_t primary_handle = 1;
    std::optional<Port> primary;
};
}
