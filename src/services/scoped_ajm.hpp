#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e data/stubs/by_library/libSceAjm.txt
inline constexpr std::array<std::string_view, 7> scoped_ajm_nids{
    "dl+4eHSzUu4", "MHur6qCsUus", "Q3dyFuwGn64", "Wi7DtlLV+KI",
    "MmpF1XsQiHw", "bkRHEYG6lEM", "pIpGiaYkHkM"};

// AnyPS5 7251c7a8 core/libs/prx/libSceAjm.native/src/Ajm.cpp:42,219,2355-2384.
// Only context, registration and batch descriptor setup. No decoder,
// instance, batch execution or job completion is exposed by this muted endpoint.
class ScopedAjm {
    static constexpr uint32_t invalid_parameter = 0x80930005u;
    uint32_t next_context = 1;

public:
    bool valid_context(uint32_t id) const { return id && id < next_context; }
    template<class A> void checkpoint(A& ar) { ar(next_context); }

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto& [initialize, finalize, register_module, unregister_module,
                     batch_init, register_memory, unregister_memory] = scoped_ajm_nids;
        if (nid == initialize) {
            // The first argument is ignored. A failed copyout consumes no ID.
            if (!r.rsi || r.rsi > UINT64_MAX - 3) return invalid_parameter;
            if (!next_context) throw std::runtime_error("scoped_ajm_context_exhausted");
            static_assert(std::endian::native == std::endian::little);
            const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(next_context);
            if (memory.write(r.rsi, bytes) != cpu::CopyResult::ok) return invalid_parameter;
            ++next_context;
            return 0;
        }
        // Ajm.cpp:2386-2397,2471-2480. Memory registration has no host
        // mapping effect. Batch initialization writes only AjmBatchInfo.
        if (nid == register_memory || nid == unregister_memory) return 0;
        if (nid == batch_init) {
            if (!r.rdi || !r.rdx || r.rdx > UINT64_MAX - 23) return invalid_parameter;
            const std::array<uint64_t, 3> info{r.rdi, 0, r.rsi};
            const auto bytes = std::bit_cast<std::array<uint8_t, 24>>(info);
            return memory.write(r.rdx, bytes) == cpu::CopyResult::ok ? 0 : invalid_parameter;
        }
        if (nid == register_module) return r.rdx ? invalid_parameter : 0;
        if (nid == finalize || nid == unregister_module) return 0;
        throw std::runtime_error("unsupported_scoped_ajm");
    }
};
}
