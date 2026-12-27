#pragma once

#include "services/memory.hpp"

#include <string_view>

namespace ps5::services {
// SysV entry points in AnyPS5 7251c7a8, core/libs/prx/libc/src/
// FileAndHeap.cpp, StdioExtras.cpp (_Znam, _ZdaPv) and Strings.cpp.
inline constexpr std::string_view calloc_nid = "2X5agFjKxMc";
inline constexpr std::string_view array_new_nid = "hdm0YfMa7TQ";
inline constexpr std::string_view array_delete_nid = "MLWl90SFWNE";

// Full dispatch set. Reuse existing libc trap addresses for catalog hits.
inline constexpr std::array<std::string_view, 11> scoped_memory_nids{
    malloc_nid, calloc_nid, realloc_nid, free_nid,
    operator_new_nid, operator_delete_nid, array_new_nid, array_delete_nid,
    memset_nid, memcpy_nid, memmove_nid
};

inline uint64_t scoped_calloc(Heap& heap, cpu::GuestMemory& memory, uint64_t count, uint64_t size) {
    if (size && count > Heap::capacity / size) return 0;
    const auto bytes = count * size;
    const auto address = heap.malloc(bytes);
    if (!address || !bytes) return address;
    try {
        // Unlike arbitrary memset, a fresh allocation may span the full arena.
        // Use one checked write so a denied page cannot leave a partial fill.
        const std::vector<uint8_t> zeros(bytes);
        if (memory.write(address, zeros) != cpu::CopyResult::ok)
            throw std::runtime_error("calloc_write_denied");
    } catch (...) {
        heap.free(address);
        throw;
    }
    return address;
}

// Match the existing scoped direct-map fill ceiling. Only the explicit
// large-mappings profile may lift ordinary guest data to this limit.
inline constexpr uint64_t scoped_large_fill_limit = 128ull << 20;

// Caller qualifies the bare NID and maps the session's Heap arenas RW before
// dispatch. Return the guest RAX value. No host pointer crosses this boundary.
inline uint64_t scoped_memory(std::string_view nid, Heap& heap, cpu::GuestMemory& memory,
                              const cpu::Registers& r, bool large_mappings = false) {
    if (nid == malloc_nid) return heap.malloc(r.rdi);
    if (nid == calloc_nid) return scoped_calloc(heap, memory, r.rdi, r.rsi);
    if (nid == realloc_nid) {
        if (!r.rdi) return heap.malloc(r.rsi);
        // Heap rejects a live zero resize: it cannot represent the in-place
        // empty allocation used by AnyPS5 GuestHeap.cpp::emptyInPlace.
        return heap.realloc(memory, r.rdi, r.rsi);
    }
    if (nid == operator_new_nid || nid == array_new_nid) return heap.operator_new(r.rdi);
    if (nid == free_nid || nid == operator_delete_nid || nid == array_delete_nid) {
        heap.free(r.rdi);
        return 0;
    }

    const bool fill = nid == memset_nid;
    if (!fill && nid != memcpy_nid && nid != memmove_nid)
        throw std::runtime_error("unsupported_scoped_memory");
    if (!r.rdx) return r.rdi;
    // Stack, static and other guest buffers still use GuestMemory permissions.
    // An arena range must also fit a single live allocation, excluding padding.
    auto check = [&](uint64_t address) {
        if (!address || r.rdx - 1 > UINT64_MAX - address ||
            (heap.overlaps_arena(address, r.rdx) && !heap.contains(address, r.rdx)))
            throw std::runtime_error("invalid_scoped_memory_range");
    };
    check(r.rdi);
    if (fill && large_mappings && r.rdx > max_memset_bytes) {
        if (r.rdx > scoped_large_fill_limit) throw std::runtime_error("memset_limit");
        if (memory.fill(r.rdi, static_cast<uint8_t>(r.rsi), r.rdx) != cpu::CopyResult::ok)
            throw std::runtime_error("memset_write_denied");
        return r.rdi;
    }
    if (fill) return guest_owned_memset(memory, heap, r.rdi, r.rsi, r.rdx);
    check(r.rsi);
    // Permit the bounded bulk path when at least one endpoint belongs
    // to a single live allocation. Both endpoints passed the range checks
    // above and the transfer still checks overlap and page permissions.
    if (nid == memcpy_nid && r.rdx > (1u << 20) &&
        (heap.contains(r.rdi, r.rdx) || heap.contains(r.rsi, r.rdx)))
        return guest_bulk_memcpy(memory, r.rdi, r.rsi, r.rdx);
    if (nid == memcpy_nid) return guest_memcpy(memory, r.rdi, r.rsi, r.rdx);
    return guest_memmove(memory, r.rdi, r.rsi, r.rdx);
}
}
