#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <set>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// AnyPS5 7251c7a8 core/libs/prx/libSceNet/Export.cpp:3827-3945.
// sceNetResolver{Create,Destroy,StartNtoa,StartNtoaMultipleRecords}.
inline constexpr std::array<std::string_view, 4> scoped_resolver_nids{
    "C4UgDHHPvdw", "kJlYH5uMAWI", "Nd91WaWmG2w", "RCCY01Xd+58"};

// Offline resolver. Only handle lifetimes survive a call. Never retain the
// hostname, perform a host lookup, publish addresses or signal an event.
class ScopedResolver {
    static constexpr uint32_t first = 1024, limit = 0x4000;
    std::set<uint32_t> active;

public:
    template<class A> void checkpoint(A& ar) {
        ar(active);
        if (!active.empty() && (*active.begin() < first || *active.rbegin() >= limit))
            throw std::runtime_error("invalid_resolver_checkpoint");
    }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                      uint64_t errno_address) {
        static_assert(std::endian::native == std::endian::little);
        auto fail = [&](uint32_t error) {
            if (errno_address && (errno_address > UINT64_MAX - 4 ||
                memory.write(errno_address, std::bit_cast<std::array<uint8_t, 4>>(error)) != cpu::CopyResult::ok))
                throw std::runtime_error("scoped_errno_write_denied");
            return 0x80410100u | error;
        };
        const auto& [create, destroy, ntoa, records] = scoped_resolver_nids;
        if (nid == create) {
            // Upstream ignores name and memid, and reuses the first free ID.
            if (uint32_t(r.rdx)) return fail(22);
            auto id = first;
            for (auto used : active) {
                if (used != id) break;
                ++id;
            }
            if (id == limit) throw std::runtime_error("scoped_resolver_limit");
            active.insert(id);
            return id;
        }
        const auto id = uint32_t(r.rdi);
        if (nid == destroy) return active.erase(id) ? 0 : fail(9);
        const auto flags = uint32_t(r.r9);
        if (nid == ntoa) {
            const auto timeout = int32_t(r.rcx);
            if ((timeout && timeout < 1000000) || int32_t(r.r8) < 0 || (flags & ~0x10001u))
                return fail(22);
        } else if (nid == records) {
            if (flags) throw std::runtime_error("unsupported_resolver_flags");
        } else throw std::runtime_error("unsupported_resolver_call");
        if (!r.rsi || !r.rdx) return fail(22);
        if (!active.contains(id)) return fail(9);
        // No asynchronous completion queue in the scoped offline provider.
        if (flags & 1) return fail(45);
        constexpr size_t max_host = 1025; // Darwin NI_MAXHOST
        std::array<uint8_t, 1> byte{};
        for (size_t i = 0; i < max_host; ++i) {
            if (r.rsi > UINT64_MAX - i || memory.read(r.rsi + i, byte) != cpu::CopyResult::ok)
                return fail(14);
            if (!byte[0]) {
                fail(2); // lookup_host sets ENOENT, returns NET_ERROR_RESOLVER_ENODNS.
                return 0x804101e1u;
            }
        }
        return fail(63);
    }
};
}
