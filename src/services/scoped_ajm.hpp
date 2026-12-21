#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e data/stubs/by_library/libSceAjm.txt
inline constexpr std::array<std::string_view, 4> scoped_ajm_nids{
    "dl+4eHSzUu4", "MHur6qCsUus", "Q3dyFuwGn64", "Wi7DtlLV+KI"};

// AnyPS5 7251c7a8 core/libs/prx/libSceAjm.native/src/Ajm.cpp:42,219,2355-2384.
// Only context issuance and module registration are modeled. No decoder,
// instance, batch or job completion is exposed by this muted endpoint.
class ScopedAjm {
    static constexpr uint32_t invalid_parameter = 0x80930005u;
    uint32_t next_context = 1;

public:
    template<class A> void checkpoint(A& ar) { ar(next_context); }

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto& [initialize, finalize, register_module, unregister_module] = scoped_ajm_nids;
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
        if (nid == register_module) return r.rdx ? invalid_parameter : 0;
        if (nid == finalize || nid == unregister_module) return 0;
        throw std::runtime_error("unsupported_scoped_ajm");
    }
};
}
