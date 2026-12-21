#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs data/stubs/by_library/libSceNpTrophy2.txt.
inline constexpr std::array<std::string_view, 7> scoped_trophy_nids{
    "Bagshr7OQ6Q", "Gz1rmUZpROM", "bIDov3wBu5Q", "d8P11CI40KE",
    "sUXGfNMalIo", "sysY2FHYff4", "wVqxM58sIKs"
};

// AnyPS5 7251c7a8 libSceNpTrophy2/src/{Context,Handle,GameInfo}.cpp.
// Context IDs are never reused. Owner lookups only warm an optional title
// metadata cache at registration, which this lifecycle-only service omits.
// No package queries, persistence, trophy awards or callback delivery.
class ScopedTrophy {
    uint32_t next_context = 1;

public:
    template<class A> void checkpoint(A& ar) { ar(next_context); }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        static_assert(std::endian::native == std::endian::little);
        const auto& [create_context, create_handle, register_context, destroy_handle,
                     register_callback, destroy_context, unregister_callback] = scoped_trophy_nids;
        if (nid == create_context || nid == create_handle) {
            const uint32_t id = nid == create_context ? next_context : 1u;
            if (id > INT32_MAX) throw std::runtime_error("trophy_context_limit");
            const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(id);
            if (!r.rdi || r.rdi > UINT64_MAX - 3 || memory.write(r.rdi, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_trophy_memory");
            if (nid == create_context) ++next_context;
            return 0;
        }
        // The reference accepts unknown IDs here, including after destruction.
        // Registration of an unlock callback also ignores both arguments.
        if (nid == register_context || nid == destroy_context || nid == destroy_handle ||
            nid == register_callback || nid == unregister_callback) return 0;
        throw std::runtime_error("unsupported_trophy_call");
    }
};
} // namespace ps5::services
