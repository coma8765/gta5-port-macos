#pragma once
#include "runtime/dynamic_import.hpp"
#include <span>

namespace ps5::runtime {
// Only for an already validated import in the ordinary service drain. The
// engine independently checks the native predecessor, bank and checked RET.
inline bool resumable_math(const DynamicImport& import, bool traced, unsigned main_thread,
                           unsigned thread, std::span<const unsigned> runnable) {
    if (traced || thread != main_thread || runnable.size() != 1 || runnable.front() != thread ||
        !import.matches || !import.ordinary || !import.scalar || !import.service) return false;
    // Keep the same register-only subset as the shadow. The general float_math
    // family includes handlers that write through guest pointers.
    switch (*import.service) {
    case Service::scalar_math: case Service::ldexp: case Service::powf:
    case Service::sinf: case Service::cosf: case Service::fmodf: case Service::remainderf:
        return true;
    default: return false;
    }
}
}
