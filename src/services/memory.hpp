#pragma once

#include "ps5/cpu.hpp"
#include "services/heap.hpp"
#include "services/libc_binding.hpp"
#ifdef PS5_ARM_COPY_TIMING
#include "cpu/arm_copy_timing.hpp"
#endif

#include <vector>

namespace ps5::services {
inline constexpr auto memcpy_nid = "Q3VBxCXhUHs";
inline constexpr auto memmove_nid = "+P6FRGH4LfA";
inline constexpr auto memset_nid = "8zTFvBIAIN8";
inline constexpr uint64_t max_memset_bytes = 1024 * 1024;

inline bool memcpy_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, memcpy_nid);
}

inline bool memmove_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, memmove_nid);
}

inline bool memset_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, memset_nid);
}

namespace detail {
enum class Transfer { copy, move, bulk_copy };

inline uint64_t transfer(cpu::GuestMemory& memory, uint64_t dst, uint64_t src, uint64_t length,
                         Transfer operation) {
    if (!length) return dst;
    const bool copy = operation != Transfer::move;
    const uint64_t limit = operation == Transfer::bulk_copy ? 2 * 1024 * 1024 : 1024 * 1024;
    if (length > limit) throw std::runtime_error(copy ? "memcpy_limit" : "memmove_limit");
    // Check overlap without forming a potentially wrapping end address.
    if (copy && (dst > src ? dst - src : src - dst) < length)
        throw std::runtime_error("memcpy_overlap");
#ifdef PS5_ARM_COPY_TIMING
    cpu::ArmCopyTiming::Transfer timer(length);
#endif
#ifdef PS5_ARM_DIRECT_COPY
    if (operation == Transfer::copy && src && dst && memory.try_direct_copy(dst, src, length)) {
#ifdef PS5_ARM_COPY_TIMING
        timer.direct();
#endif
        return dst;
    }
#endif

    // Snapshot first for both directions of overlap. GuestMemory validates
    // the entire destination before its single write, including page tails.
    std::vector<uint8_t> bytes(length);
    if (!src || memory.read(src, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error(copy ? "memcpy_read_denied" : "memmove_read_denied");
    if (!dst || memory.write(dst, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error(copy ? "memcpy_write_denied" : "memmove_write_denied");
    return dst;
}
}

inline uint64_t guest_memcpy(cpu::GuestMemory& memory, uint64_t dst, uint64_t src, uint64_t length) {
    return detail::transfer(memory, dst, src, length, detail::Transfer::copy);
}

// The libc memset ABI permits a byte-valued fill and returns its destination.
// A single checked write makes the range validation atomic from the guest's
// perspective, including page tails and wrapped addresses.
inline uint64_t guest_memset(cpu::GuestMemory& memory, uint64_t dst, uint64_t value, uint64_t length) {
    if (length > max_memset_bytes) throw std::runtime_error("memset_limit");
    const std::vector<uint8_t> bytes(length, static_cast<uint8_t>(value));
    if (memory.write(dst, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("memset_write_denied");
    return dst;
}

// Only explicitly opted-in calls may exceed the ordinary 1 MiB limit.
inline uint64_t guest_bulk_memcpy(cpu::GuestMemory& memory, uint64_t dst, uint64_t src, uint64_t length) {
    return detail::transfer(memory, dst, src, length, detail::Transfer::bulk_copy);
}

// Large zero fills are opt-in. One checked write covers every page.
inline uint64_t guest_bulk_zero(cpu::GuestMemory& memory, uint64_t dst, uint64_t length) {
    if (length > 8 * 1024 * 1024) throw std::runtime_error("memset_limit");
    if (!dst) throw std::runtime_error("memset_write_denied");
    if (!length) return dst;
    const std::vector<uint8_t> zeros(length, 0);
    if (memory.write(dst, zeros) != cpu::CopyResult::ok)
        throw std::runtime_error("memset_write_denied");
    return dst;
}

// The live continuation can use the same bulk-zero operation for an entire
// currently owned heap span. Ordinary byte fills keep their original limit.
inline uint64_t guest_owned_memset(cpu::GuestMemory& memory, const Heap& heap, uint64_t dst,
                                   uint64_t value, uint64_t length) {
    if (length <= max_memset_bytes) return guest_memset(memory, dst, value, length);
    if (static_cast<uint8_t>(value) != 0 || !heap.contains(dst, length))
        throw std::runtime_error("memset_limit");
    return guest_bulk_zero(memory, dst, length);
}

inline uint64_t guest_memmove(cpu::GuestMemory& memory, uint64_t dst, uint64_t src, uint64_t length) {
    return detail::transfer(memory, dst, src, length, detail::Transfer::move);
}
}
