#pragma once
#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <optional>

namespace ps5::services {
// https://github.com/zecoxao/sce_symbols/blob/2883963a0a514ba6e77407a08ef4730a65e88254/aerolib.csv#L5288-L5291
inline constexpr auto mutex_lock_nid = "iS4aWbUonl0";
inline constexpr auto mutex_unlock_nid = "gTuXQwP9rrs";

inline bool mutex_lock_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, mutex_lock_nid);
}
inline bool mutex_unlock_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, mutex_unlock_nid);
}

// One registry per session. Registration does not execute a destructor.
class ConstructorServices {
    struct Destructor {
        uint64_t callback, argument, dso;
    };
    std::vector<Destructor> destructors;
    // Only mutex type 2 is supported. Handles are one-based indices.
    struct Mutex {
        uint64_t slot;
        std::optional<unsigned> owner;
    };
    std::vector<Mutex> mutexes;
public:
    void destroy_mutex(cpu::GuestMemory&, uint64_t address);
    uint32_t mutex(cpu::GuestMemory&, unsigned thread, uint64_t address, bool unlock);
    // The caller checks the guest call frame and executable callback range.
    void invoke(cpu::Engine&, unsigned thread, const loader::Binding&,
                const cpu::Registers&, uint64_t trap);
};
}
