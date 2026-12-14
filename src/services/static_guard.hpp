#pragma once
#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

namespace ps5::services {
// https://github.com/zecoxao/sce_symbols/blob/2883963a0a514ba6e77407a08ef4730a65e88254/aerolib.csv
inline constexpr auto guard_acquire_nid = "3GPpjQdAMTw";
inline constexpr auto guard_release_nid = "9rAeANT2tyE";

inline bool guard_acquire_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, guard_acquire_nid);
}

inline bool guard_release_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, guard_release_nid);
}

// One static initializer after all worker joins. The caller pins its guest slot.
// Itanium C++ ABI 3.3.2 and AnyPS5 7251c7a862859da6026950850db2287ae027ba14,
// core/libs/prx/libc/src/exception/GuardSupport.cpp:12-37 (initialized, busy).
class StaticGuard {
    using Word = std::array<uint8_t, 8>;
    static constexpr Word pending{0, 1}, done{1};
    uint64_t slot_{};
    bool active_{};

    Word read(cpu::GuestMemory& memory, uint64_t addr) const {
        Word word{};
        if (!addr || addr % 8 || addr > UINT64_MAX - word.size() || (slot_ && slot_ != addr) ||
            memory.read(addr, word) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_static_guard");
        return word;
    }

public:
    uint64_t acquire(cpu::GuestMemory& memory, uint64_t addr) {
        if (active_) throw std::runtime_error("recursive_static_guard");
        const auto word = read(memory, addr);
        if (word == done) {
            slot_ = addr;
            return 0;
        }
        if (slot_ || word != Word{}) throw std::runtime_error("invalid_static_guard");
        if (memory.write(addr, pending) != cpu::CopyResult::ok)
            throw std::runtime_error("static_guard_unwritable");
        slot_ = addr;
        active_ = true;
        return 1;
    }

    uint64_t release(cpu::GuestMemory& memory, uint64_t addr) {
        if (!active_ || read(memory, addr) != pending)
            throw std::runtime_error("invalid_static_guard");
        if (memory.write(addr, done) != cpu::CopyResult::ok)
            throw std::runtime_error("static_guard_unwritable");
        active_ = false;
        return 0;
    }
};
}
