#pragma once

#include "scoped_ampr.hpp"

namespace ps5::services {
// ps5rs libSceAmpr.txt, unversioned ABI only.
inline constexpr std::array<std::string_view, 11> ampr_sync_nids{
    "V7GQTEeUfhw", "FrCNL9TQ8ms", "sJXyWHjP-F8", "3wn42MWTzTs",
    "FI2JD0jAHCs", "gSF5OsXdfIg", "ZLWtNUP6R5E",
    "jIlc4p5dSD0", "6jLL5BIZ88U", "C+IEj+BsAFM", "4muPEJ-x5N8"
};

// AnyPS5 7251c7a8 libSceAmpr/Export.cpp:361-442 and
// libkernel/Apr/include/AprCommandBuffer.hpp. Record commands only.
// ScopedApr rejects unsupported opcodes before executing any batch effects.
inline uint64_t ampr_sync(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    using namespace ampr_detail;
    const auto& [wait_address, wait_counter, store_address, store_counter, time, counter, pair,
                 size_wait_address, size_wait_counter, size_address, size_counter] = ampr_sync_nids;
    if (nid == size_wait_address || nid == size_wait_counter) return 40;
    if (nid == size_address) return 32;
    if (nid == size_counter) return 24;

    constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, busy = 0x80020010, perm = 0x80020001;
    const bool wait = nid == wait_address || nid == wait_counter;
    std::array<uint64_t, 5> packet{};
    uint32_t size = 24;
    if (wait) {
        const auto compare = uint8_t(r.rcx);
        if (compare >= 4 || uint8_t(r.r8) >= 2) return invalid;
        size = 40;
        packet[3] = UINT64_MAX;
        packet[4] = uint64_t(compare) << 32;
        if (nid == wait_counter) {
            if (uint8_t(r.rsi) >= 128) return invalid;
            packet[0] = 5;
            packet[2] = uint32_t(r.rdx);
            packet[4] |= (1ull << 40) | uint8_t(r.rsi); // Size4
        } else {
            // Legacy wait checks alignment alone. No target is dereferenced.
            if (r.rsi & 7) return invalid;
            packet[0] = 4;
            packet[1] = r.rsi;
            packet[2] = r.rdx;
        }
    } else if (nid == store_counter) {
        if (uint8_t(r.rsi) >= 128) return invalid;
        packet[0] = 3;
        packet[1] = (1ull << 32) | uint8_t(r.rsi); // Size4, Store
        packet[2] = uint32_t(r.rdx);
    } else {
        if (nid != store_address && nid != time && nid != counter && nid != pair)
            throw std::runtime_error("unsupported_ampr_sync");
        if (!r.rsi || (r.rsi & 7)) return invalid;
        packet[1] = r.rsi;
        if (nid == store_address) {
            size = 32;
            packet[0] = 2;
            packet[2] = r.rdx;
        } else if (nid == time) {
            packet[0] = 7;
        } else {
            const auto index = uint8_t(r.rdx);
            if (index >= 128 || (nid == pair && (index & 1))) return invalid;
            packet[0] = nid == pair ? 9 : 8;
            packet[2] = index;
            if (nid == pair) packet[2] |= uint64_t(index + 1) << 32;
        }
    }
    packet[0] |= uint64_t(size) << 32;
    if (!r.rdi) return invalid;
    Buffer b{};
    if (!valid(r.rdi, sizeof(b)) || memory.read(r.rdi, bytes(b)) != cpu::CopyResult::ok) return fault;
    if (!b.base || (!wait && (b.recording & 2))) return perm;
    if (size > b.size || b.offset > b.size - size) return busy;
    if (b.count >= 0x7fffffffu) return invalid;
    if (b.base > UINT64_MAX - b.offset) return fault;
    const auto dest = b.base + b.offset;
    b.offset += size;
    ++b.count;
    b.recording |= 4;
    return publish(memory, {{dest, bytes(packet).first(size)}, {r.rdi, bytes(b)}}) ? 0 : fault;
}
}
