#pragma once

#include "ps5/loader.hpp"
#include "services/memory.hpp"
#include "services/allocation.hpp"

#include <algorithm>
#include <string_view>

namespace ps5::services {
inline constexpr std::array<std::string_view, 3> transfer_nids{memset_nid, memcpy_nid, memmove_nid};

// Match the existing scoped direct-map fill ceiling. Only the explicit
// large-mappings profile may lift ordinary guest data to this limit.
inline constexpr uint64_t scoped_large_fill_limit = 128ull << 20;

// The validated image owns disjoint PT_LOADs. Exclude file bytes and
// page rounding even when GuestMemory permits writes to both.
inline bool writable_bss(const loader::Mapping& image, uint64_t dst, uint64_t length) {
    if (dst < image.bias) return false;
    const auto address = dst - image.bias;
    return std::ranges::any_of(image.module.segments, [&](const auto& segment) {
        if ((segment.flags & 3) != 2 || address < segment.vaddr) return false;
        const auto offset = address - segment.vaddr;
        return offset >= segment.filesz && offset < segment.memsz && length <= segment.memsz - offset;
    });
}

// Caller qualifies the bare NID and maps the session's Heap arenas RW before
// dispatch. Return the guest RAX value. No host pointer crosses this boundary.
inline uint64_t scoped_memory(std::string_view nid, Heap& heap, cpu::GuestMemory& memory,
                              const cpu::Registers& r, bool large_mappings = false,
                              const loader::Mapping* image = nullptr) {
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
    if (fill && image && r.rdx > max_memset_bytes && static_cast<uint8_t>(r.rsi) == 0 &&
        writable_bss(*image, r.rdi, r.rdx))
        return guest_bulk_zero(memory, r.rdi, r.rdx);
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
