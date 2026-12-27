#pragma once
#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"
#include "services/scoped_cxx_sync.hpp"

namespace ps5::services {
inline constexpr auto cxa_atexit_nid = "tsvEmnenz48";

struct CxxExit {
    uint64_t callback, argument, dso;
    bool takes_argument;

    // Callers validate executable ranges and apply the session's limit.
    static CxxExit from_call(const cpu::Registers& r, bool cxa) {
        return {r.rdi, cxa ? r.rsi : 0, cxa ? r.rdx : 0, cxa};
    }
};

inline bool mutex_lock_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, mutex_lock_nid);
}
inline bool mutex_unlock_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, mutex_unlock_nid);
}

// One registry per session. Registration does not execute a destructor.
class ConstructorServices {
    std::vector<CxxExit> destructors;
    CxxSync<CxxScheduling::serialized> sync;
public:
    void destroy_mutex(cpu::GuestMemory&, uint64_t address);
    uint32_t mutex(cpu::GuestMemory&, unsigned thread, uint64_t address, bool unlock);
    // The caller checks the guest call frame and executable callback range.
    void invoke(cpu::Engine&, unsigned thread, const loader::Binding&,
                const cpu::Registers&, uint64_t trap);
};
}
