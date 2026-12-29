#pragma once
#include "services/heap.hpp"

namespace ps5::services {
// SysV entry points in AnyPS5 7251c7a8, core/libs/prx/libc/src/
// FileAndHeap.cpp, StdioExtras.cpp (_Znam, _ZdaPv) and Strings.cpp.
inline constexpr std::string_view calloc_nid = "2X5agFjKxMc";
inline constexpr std::string_view memalign_nid = "Ujf3KzMvRmI";
inline constexpr std::string_view reallocalign_nid = "OGybVuPAhAY";
inline constexpr std::string_view posix_memalign_nid = "cVSk9y8URbc";
inline constexpr std::string_view malloc_stats_fast_nid = "KuOuD58hqn4";
inline constexpr std::string_view array_new_nid = "hdm0YfMa7TQ";
inline constexpr std::string_view array_delete_nid = "MLWl90SFWNE";

inline constexpr std::string_view aligned_new_nid = "3yxLpdKD0RA";
inline constexpr std::string_view aligned_delete_nid = "bZx+FFSlkUM";
inline constexpr std::string_view sized_aligned_delete_nid = "nwujzxOPXzQ";

// Keep the original callback slot order. Aligned forms are CRT exports.
inline constexpr std::array<std::string_view, 12> allocation_nids{
    malloc_nid, calloc_nid, realloc_nid, free_nid,
    operator_new_nid, operator_delete_nid, array_new_nid, array_delete_nid,
    aligned_new_nid, aligned_delete_nid, sized_aligned_delete_nid, memalign_nid
};
inline constexpr auto callback_allocation_nids = std::span(allocation_nids).first<8>();
inline constexpr auto aligned_nids = std::span(allocation_nids).subspan<8, 3>();

// Prepare guest output in free space. Ownership changes only after the
// serialized service return, without copying the session's allocation maps.
struct Allocation {
    uint64_t address{}, size{}, release{}, aligned_to{};

    uint64_t prepare(std::string_view nid, const Heap& heap, cpu::GuestMemory& memory,
                     const cpu::Registers& r) {
        if (nid == memalign_nid) {
            // AnyPS5 7251c7a8 FileAndHeap.cpp:417,1651. The default heap
            // rounds up to at least 32 bytes. Ordinary free owns this block.
            if (r.rdi > Heap::capacity) return 0;
            size = r.rsi;
            address = heap.candidate(size, std::bit_ceil(std::max<uint64_t>(32, r.rdi)));
            return address;
        }
        if (nid == aligned_new_nid) {
            aligned_to = r.rsi;
            if (!std::has_single_bit(aligned_to) || aligned_to > Heap::capacity)
                throw std::runtime_error("invalid_aligned_new");
            size = std::max<uint64_t>(1, r.rdi);
            address = heap.candidate(size, aligned_to);
            if (!address) throw std::runtime_error("aligned_new_exhausted");
            return address;
        }
        if (nid == aligned_delete_nid || nid == sized_aligned_delete_nid) {
            const bool sized = nid == sized_aligned_delete_nid;
            aligned_to = sized ? r.rdx : r.rsi;
            if (r.rdi && (!aligned_to || !heap.releasable(r.rdi, aligned_to) ||
                          (sized && !heap.owns(r.rdi, std::max<uint64_t>(1, r.rsi))))) {
                heap.trace_invalid_free(r.rdi);
                throw std::runtime_error("invalid_aligned_delete");
            }
            release = r.rdi;
            return r.rax;
        }
        if (nid == free_nid || nid == operator_delete_nid || nid == array_delete_nid) {
            if (r.rdi && !heap.releasable(r.rdi)) {
                heap.trace_invalid_free(r.rdi);
                throw std::runtime_error("invalid_heap_free");
            }
            release = r.rdi;
            return r.rax;
        }
        size = r.rdi;
        if (nid == realloc_nid) {
            size = r.rsi;
            address = r.rdi ? heap.prepare_realloc(memory, r.rdi, size) : heap.candidate(size);
            if (address) release = r.rdi;
            return address;
        }
        if (nid == calloc_nid) {
            if (r.rsi && size > heap.request_limit() / r.rsi) return 0;
            size *= r.rsi;
        } else if (nid != malloc_nid && nid != operator_new_nid && nid != array_new_nid) {
            throw std::runtime_error("unsupported_allocation");
        }
        const auto result = heap.candidate(size);
        if (!result && (nid == operator_new_nid || nid == array_new_nid))
            throw std::runtime_error("operator_new_exhausted");
        if (result && size && nid == calloc_nid &&
            memory.write(result, std::vector<uint8_t>(size)) != cpu::CopyResult::ok)
            throw std::runtime_error("calloc_write_denied");
        address = result;
        return address;
    }

    void commit(Heap& heap) const {
        if (address) heap.publish(address, size, aligned_to);
        if (release) heap.free(release, aligned_to);
    }
};
}
