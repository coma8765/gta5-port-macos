#pragma once

#include "ps5/cpu.hpp"

#include <bit>
#include <string_view>

namespace ps5::services {
// ps5rs libc.txt: _Atomic_{load,compare_exchange_weak,fetch_add,fetch_sub}_4.
inline constexpr std::array<std::string_view, 4> scoped_atomic_nids{
    "cjZEuzHkgng", "0AgCOypbQ90", "iPBqs+YUUFw", "2HnmKiLmV6s"
};

// AnyPS5 7251c7a8 libc/src/RuntimeSupport.cpp:171-190 and
// include/specifics/gcc/AtomicOps.hpp execute all four as seq_cst.
// Only valid while all guest execution is serialized across the entire call.
// GuestMemory checks a whole write before copying. Each path writes at most once.
inline uint32_t scoped_atomic(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    static_assert(std::endian::native == std::endian::little);
    const auto& [load, cas, add, sub] = scoped_atomic_nids;
    if (nid != load && nid != cas && nid != add && nid != sub)
        throw std::runtime_error("unsupported_scoped_atomic");

    auto order = [](uint32_t value, bool read_only) {
        if (value > 5 || (read_only && (value == 3 || value == 4)))
            throw std::runtime_error("scoped_atomic_order");
    };
    if (nid == cas) {
        order(uint32_t(r.rcx), false);
        order(uint32_t(r.r8), true);
        if (r.rdi == r.rsi) throw std::runtime_error("scoped_atomic_alias");
    } else {
        order(uint32_t(nid == load ? r.rsi : r.rdx), nid == load);
    }

    using Bytes = std::array<uint8_t, 4>;
    auto read = [&](uint64_t address) {
        if (!address || address % 4) throw std::runtime_error("scoped_atomic_address");
        Bytes bytes{};
        if (memory.read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_atomic_read_denied");
        return std::bit_cast<uint32_t>(bytes);
    };
    auto write = [&](uint64_t address, uint32_t value) {
        if (memory.write(address, std::bit_cast<Bytes>(value)) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_atomic_write_denied");
    };
    const uint32_t old = read(r.rdi);
    if (nid == load) return old;
    if (nid == cas) {
        // Weak CAS is permitted to succeed whenever expected matches.
        if (old != read(r.rsi)) {
            write(r.rsi, old);
            return 0;
        }
        write(r.rdi, uint32_t(r.rdx));
        return 1;
    }
    const uint32_t delta = uint32_t(r.rsi);
    write(r.rdi, nid == add ? old + delta : old - delta);
    return old;
}
}
