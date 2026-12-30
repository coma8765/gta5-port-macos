#pragma once

#include "services/scoped_system_extra.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e data/stubs/by_library/libSceNpTrophy2.txt.
inline constexpr std::array<std::string_view, 7> scoped_trophy_nids{
    "Bagshr7OQ6Q", "Gz1rmUZpROM", "bIDov3wBu5Q", "d8P11CI40KE",
    "sUXGfNMalIo", "sysY2FHYff4", "wVqxM58sIKs"
};
inline constexpr std::array<std::string_view, 6> scoped_plugin_trophy_nids{
    "DoZWauG8mu0", "2QgUy+xJqS0", "6IjXJUy6ZnA", "-9LLVU0uvs8", "BsE-m8JxIOg", "EHQEDVXZ0TI"
};

// AnyPS5 7251c7a8 libSceNpTrophy2/src/{Context,Handle,GameInfo,GroupInfo,TrophyInfo}.cpp.
// Context IDs are never reused. Owner lookups only warm an optional title
// metadata cache at registration. The offline profile has no trophy package,
// persistence, awards or callback delivery.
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
            if (!scoped_io::put(memory, r.rdi, id))
                throw std::runtime_error("invalid_trophy_memory");
            if (nid == create_context) ++next_context;
            return 0;
        }
        // The reference accepts unknown IDs here, including after destruction.
        // Registration of an unlock callback also ignores both arguments.
        const auto& [group, game_icon, group_icon, trophy_icon, reward_icon, show] = scoped_plugin_trophy_nids;
        if (nid == register_context || nid == destroy_context || nid == destroy_handle ||
            nid == register_callback || nid == unregister_callback || nid == show) return 0;
        // NpTrophy2Types.hpp and GroupInfo.cpp. Retain the requested ID,
        // leaving counts, title and progress empty in the absence of metadata.
        if (nid == group) {
            using Details = std::array<uint32_t, 38>;
            using Data = std::array<uint32_t, 8>;
            if ((!r.rcx && !r.r8) || (r.rcx && !scoped_io::writable<Details>(memory, r.rcx)) ||
                (r.r8 && !scoped_io::writable<Data>(memory, r.r8)))
                throw std::runtime_error("invalid_trophy_memory");
            const auto id = int32_t(r.rdx) < 0 ? 0u : uint32_t(r.rdx);
            if ((r.rcx && !scoped_io::put(memory, r.rcx, Details{id})) ||
                (r.r8 && !scoped_io::put(memory, r.r8, Data{id})))
                throw std::runtime_error("invalid_trophy_memory");
            return 0;
        }
        if (nid == game_icon || nid == group_icon || nid == trophy_icon || nid == reward_icon) {
            const auto output = nid == game_icon ? r.rcx : r.r8;
            if (output && !scoped_io::put(memory, output, uint64_t{}))
                throw std::runtime_error("invalid_trophy_memory");
            return uint32_t(-2141898479); // SCE_NP_TROPHY2_ERROR_ICON_FILE_NOT_FOUND
        }
        throw std::runtime_error("unsupported_trophy_call");
    }
};
} // namespace ps5::services
