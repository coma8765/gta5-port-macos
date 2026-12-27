#pragma once
#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"
#include <array>

namespace ps5::services {
// https://github.com/zecoxao/sce_symbols/blob/2883963a0a514ba6e77407a08ef4730a65e88254/aerolib.csv
inline constexpr auto guard_acquire_nid = "3GPpjQdAMTw";
inline constexpr auto guard_release_nid = "9rAeANT2tyE";

inline constexpr auto guard_abort_nid = "2emaaluWzUw";

inline bool guard_acquire_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, guard_acquire_nid);
}

inline bool guard_release_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, guard_release_nid);
}

// Itanium C++ ABI 3.3.2 and AnyPS5 7251c7a862859da6026950850db2287ae027ba14,
// core/libs/prx/libc/src/exception/GuardSupport.cpp:12-49. Only the first
// two bytes belong to the guard protocol. Validate the complete guest
// object before changing ownership, including on abort and failed writes.
class StaticGuards {
    static constexpr uint64_t limit = 1ull << 47;
    struct Guard { uint64_t address, owner; };
    std::array<Guard, 64> active{};
    size_t depth{};

public:
    template<class A> void checkpoint(A& ar) {
        ar(active, depth);
        if (depth > active.size()) throw std::runtime_error("checkpoint_cxx_state");
        for (size_t i = 0; i < depth; ++i) {
            const auto address = active[i].address;
            if (!address || address % 8 || address > limit - 8)
                throw std::runtime_error("checkpoint_cxx_state");
            for (size_t j = 0; j < i; ++j)
                if (active[j].address == address) throw std::runtime_error("checkpoint_cxx_state");
        }
    }

    // A verified zero-filled BSS slot has stricter invariants than an
    // arbitrary ABI object. A pinned, completed slot cannot be reset.
    enum class Storage { object, bss, completed };

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                      Storage storage = Storage::object) {
        using Word = std::array<uint8_t, 8>;
        Word word{};
        if (!r.rdi || r.rdi % 8 || r.rdi > limit - 8 ||
            memory.read(r.rdi, word) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_scoped_cxx_read");
        if (storage != Storage::object && word != Word{1} &&
            (storage == Storage::completed || (word != Word{} && word != Word{0, 1})))
            throw std::runtime_error("invalid_static_guard");
        auto store = [&](uint8_t initialized, uint8_t busy) {
            word[0] = initialized;
            word[1] = busy;
            if (memory.write(r.rdi, word) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_scoped_cxx_write");
        };
        if (nid == guard_acquire_nid) {
            for (size_t i = 0; i < depth; ++i) {
                if (active[i].address != r.rdi) continue;
                if (active[i].owner != r.fs && !word[0] && word[1] == 1)
                    throw std::runtime_error("scoped_lock_wait");
                throw std::runtime_error("scoped_guard_busy");
            }
            if (word[0]) return 0;
            if (word[1] || depth == active.size()) throw std::runtime_error("scoped_guard_busy");
            store(0, 1);
            active[depth++] = {r.rdi, r.fs};
            return 1;
        }
        if (nid != guard_release_nid && nid != guard_abort_nid)
            throw std::runtime_error("unsupported_static_guard");
        // Worker initializers may interleave. Each owner completes its
        // innermost guard first. Joined BSS callers track slots independently.
        size_t end = depth;
        while (end && (active[end - 1].owner != r.fs ||
                       (storage == Storage::bss && active[end - 1].address != r.rdi))) --end;
        if (!end || active[end - 1].address != r.rdi || word[0] || word[1] != 1)
            throw std::runtime_error("invalid_scoped_guard_owner");
        store(nid == guard_release_nid, 0);
        for (size_t i = end; i < depth; ++i) active[i - 1] = active[i];
        active[--depth] = {};
        return r.rax;
    }
};

// One pinned initializer after all worker joins.
class StaticGuard {
    StaticGuards guards;
    uint64_t slot{};

public:
    uint64_t acquire(cpu::GuestMemory& memory, uint64_t addr) {
        if (slot && slot != addr) throw std::runtime_error("invalid_static_guard");
        const auto result = guards.dispatch(guard_acquire_nid, memory, {.rdi = addr},
            slot ? StaticGuards::Storage::completed : StaticGuards::Storage::bss);
        slot = addr;
        return result;
    }

    uint64_t release(cpu::GuestMemory& memory, uint64_t addr) {
        if (!slot || slot != addr) throw std::runtime_error("invalid_static_guard");
        return guards.dispatch(guard_release_nid, memory, {.rdi = addr}, StaticGuards::Storage::bss);
    }
};

class ContinuingStaticGuards {
    StaticGuards guards;

public:
    uint64_t call(cpu::GuestMemory& memory, uint64_t address, bool acquire,
                  uint64_t storage_begin, uint64_t storage_end) {
        if (!storage_begin || address < storage_begin || address >= storage_end ||
            storage_end - address < 8 || address % 8)
            throw std::runtime_error("invalid_continuing_static_guard_slot");
        return guards.dispatch(acquire ? guard_acquire_nid : guard_release_nid,
                               memory, {.rdi = address}, StaticGuards::Storage::bss);
    }
};
}
