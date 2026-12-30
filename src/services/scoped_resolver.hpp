#pragma once

#include "services/scoped_system_extra.hpp"

#include <array>
#include <bit>
#include <map>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e libSceNet.txt. AnyPS5 7251c7a8 libSceNet/Export.cpp
// begin_lookup, end_lookup, complete_async_lookup and sceNetResolver*.
inline constexpr std::array<std::string_view, 7> scoped_resolver_nids{
    "C4UgDHHPvdw", "kJlYH5uMAWI", "Nd91WaWmG2w", "RCCY01Xd+58",
    "J5i3hiLJMPk", "Apb4YDxKsRI", "AzqoBha7js4"};

// Complete offline without keeping guest addresses or performing host DNS.
// A repeated asynchronous lookup replaces the previous unread completion.
class ScopedResolver {
    friend class ScopedNetwork;
    static constexpr uint32_t first = 1024, limit = 0x4000;
    struct Watch {
        uint32_t mask{};
        uint64_t data{}, reported{};
    };
    struct Lookup {
        uint32_t error{}, cancel{};
        uint64_t completions{};
        bool hangup{};
        std::map<uint32_t, Watch> watches;
    };
    std::map<uint32_t, Lookup> active;

public:
    template<class A> void checkpoint(A& ar) {
        ar(active);
        for (const auto& [id, lookup] : active) {
            if (id < first || id >= limit || lookup.cancel > 3)
                throw std::runtime_error("invalid_resolver_checkpoint");
            for (const auto& [_, watch] : lookup.watches)
                if (!watch.mask || watch.reported > lookup.completions)
                    throw std::runtime_error("invalid_resolver_watch");
        }
    }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                      uint64_t errno_address) {
        static_assert(std::endian::native == std::endian::little);
        auto fail = [&](uint32_t error) {
            if (errno_address && !scoped_io::put(memory, errno_address, error))
                throw std::runtime_error("scoped_errno_write_denied");
            return 0x80410100u | error;
        };
        const auto& [create, destroy, ntoa, records, status, aton, abort] = scoped_resolver_nids;
        if (nid == create) {
            // Upstream ignores name and memid, and reuses the first free ID.
            if (uint32_t(r.rdx)) return fail(22);
            auto id = first;
            for (const auto& [used, _] : active) {
                if (used != id) break;
                ++id;
            }
            if (id == limit) throw std::runtime_error("scoped_resolver_limit");
            active.try_emplace(id);
            return id;
        }
        const auto id = uint32_t(r.rdi);
        if (nid == destroy) return active.erase(id) ? 0 : fail(9);
        auto found = active.find(id);
        if (nid == status) {
            if (!r.rsi) return fail(22);
            if (found == active.end()) return fail(9);
            return scoped_io::put(memory, r.rsi, found->second.error) ? 0 : fail(14);
        }
        if (nid == abort) {
            if (found == active.end()) return fail(9);
            const auto flags = uint32_t(r.rsi);
            if (flags & ~3u) throw std::runtime_error("unsupported_resolver_abort_flags");
            // No lookup can be in flight between calls. Preserve a one-shot
            // interrupt for each requested direction, even on repeated aborts.
            found->second.cancel |= flags;
            return 0;
        }
        const auto flags = uint32_t(r.r9);
        if (nid == ntoa) {
            const auto timeout = int32_t(r.rcx);
            if ((timeout && timeout < 1000000) || int32_t(r.r8) < 0 || (flags & ~0x10001u))
                return fail(22);
        } else if (nid == records) {
            if (flags) throw std::runtime_error("unsupported_resolver_flags");
        } else if (nid != aton) throw std::runtime_error("unsupported_resolver_call");
        if (!r.rsi || !r.rdx) return fail(22);
        if (nid == aton) {
            // StartAton copies the IPv4 address before checking the ID.
            if (int32_t(r.rcx) <= 0) return fail(22);
            uint32_t address{};
            if (!scoped_io::get(memory, r.rsi, address)) return fail(14);
        }
        if (found == active.end()) return fail(9);
        auto& lookup = found->second;
        auto complete = [&](uint32_t error) {
            const auto result = fail(error);
            // ENOENT is published in errno, ENODNS in the resolver result.
            lookup.error = error == 2 ? 0x804101e1u : result;
            if (nid != ntoa || !(flags & 1)) return lookup.error;
            lookup.hangup = error == 4;
            ++lookup.completions;
            return 0u;
        };
        const uint32_t direction = nid == aton ? 2 : 1;
        if (lookup.cancel & direction) {
            lookup.cancel &= ~direction;
            return complete(4); // EINTR
        }
        if (nid == aton) return complete(2);
        constexpr size_t max_host = 1025; // Darwin NI_MAXHOST
        std::array<uint8_t, 1> byte{};
        for (size_t i = 0; i < max_host; ++i) {
            if (r.rsi > UINT64_MAX - i || memory.read(r.rsi + i, byte) != cpu::CopyResult::ok)
                return complete(14);
            if (!byte[0]) return complete(2);
        }
        return complete(63);
    }
};
}
