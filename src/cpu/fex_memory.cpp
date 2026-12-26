#include "fex_memory.hpp"
#include <algorithm>
#include <atomic>
#include <exception>
#include <sys/mman.h>

namespace ps5::cpu {
uint64_t FexMemory::next_epoch() {
    // A window may move between engines or outlive an engine replaced
    // at the same address. Keep generations unique across owners.
    static std::atomic<uint64_t> next{1};
    const auto id = next.fetch_add(1, std::memory_order_relaxed);
    if (id >= read_only) std::terminate();
    return id;
}

uint8_t* FexMemory::Window::refill(FexMemory& memory, uint64_t address,
                                   unsigned width, bool write) {
    constexpr uint64_t end = uint64_t{1} << 47;
    if (!width || address >= end || width > end - address) return nullptr;
    // fill checks the entire operand, disallows executable bytes, and
    // populates the region cache only from this engine's own allocations.
    auto* p = memory.fill(address, width, write ? 6 : 4, 1);
    if (!p) return nullptr;
    const auto& region = *memory.cache[address / page % memory.cache.size()];
    const bool whole = region.uniform && !memory.has_gpu_fences();
    if (whole) {
        start = region.start;
        size = std::min<uint64_t>(end - start, region.permissions.size() * page);
        host = region.bytes;
    } else {
        // Only the pages touched by fill are known to be accessible.
        // Cross-page reads may have traversed mixed R and RW permissions.
        start = address - address % page;
        size = ((address - start + width + page - 1) / page) * page;
        host = p - address % page;
    }
    grant = memory.data_epoch;
    if (!write && !(whole && region.permissions.front() == 6)) grant |= read_only;
    return p;
}

FexMemory::Region::Region(uint64_t address, uint64_t size, unsigned elf)
    : start(address), permissions(size / page, static_cast<uint8_t>(elf)) {
    // macOS may round this up to 16 KiB. Only the requested 4 KiB guest
    // pages are visible, and guest code bytes are never host executable.
    auto* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) throw std::bad_alloc();
    bytes = static_cast<uint8_t*>(p);
}

FexMemory::Region::~Region() {
    munmap(bytes, page * permissions.size());
}

uint8_t* FexMemory::map(uint64_t address, uint64_t size, unsigned elf) {
    require_paused();
    if (!size || (address | size) % page || size > UINT64_MAX - address || elf > 7)
        throw std::invalid_argument("invalid_mapping");
    auto next = regions.upper_bound(address);
    if (next != regions.end() && next->second.start < address + size)
        throw std::runtime_error("overlapping_guest_mapping");
    auto* bytes = regions.try_emplace(next, address + size, address, size, elf)->second.bytes;
    if (elf & 1) bump_text_epoch();
    return bytes;
}

void FexMemory::discard_unpublished(uint64_t address, uint64_t size) {
    require_paused();
    auto it = regions.find(address + size);
    if (it == regions.end() || it->second.start != address)
        throw std::logic_error("invalid_mapping_rollback");
    tlb.fill({});
    cache.fill(nullptr);
    data_epoch = code_epoch = next_epoch();
    regions.erase(it);
}

void FexMemory::protect(uint64_t address, uint64_t size, unsigned elf) {
    require_paused();
    if (!size || (address | size) % page || size > UINT64_MAX - address || (elf != 4 && elf != 6))
        throw std::invalid_argument("invalid_data_protection");
    const auto end = address + size;
    const auto first = regions.upper_bound(address);
    // Validate before changing any fragment. No allocations on commit.
    for (bool commit : {false, true}) {
        // No negative translations are cached. Mapping disjoint new
        // storage needs no invalidation, but permissions are in the tag.
        if (commit) {
            tlb.fill({});
            data_epoch = code_epoch = next_epoch();
        }
        auto pos = address;
        for (auto it = first; pos < end; ++it) {
            if (it == regions.end() || it->second.start > pos)
                throw std::invalid_argument("invalid_data_range");
            auto& region = it->second;
            auto next = std::min(end, it->first);
            const auto lo = region.permissions.begin() + (pos - region.start) / page;
            const auto hi = region.permissions.begin() + (next - region.start) / page;
            if (commit) {
                region.uniform = (lo == region.permissions.begin() && hi == region.permissions.end()) ||
                                 (region.uniform && region.permissions.front() == elf);
                std::fill(lo, hi, static_cast<uint8_t>(elf));
            } else if (!std::all_of(lo, hi, [](auto f) { return f == 4 || f == 6; }))
                throw std::invalid_argument("invalid_data_range");
            pos = next;
        }
    }
}

bool FexMemory::gpu_page(uint64_t address) const {
    const auto base = address - address % page;
    const auto it = std::partition_point(gpu_ranges.begin(), gpu_ranges.end(), [base](const auto& range) {
        return range.address + range.size <= base;
    });
    return it != gpu_ranges.end() && it->address <= (base | (page - 1));
}

void FexMemory::fence_gpu_pages(std::span<const GpuWriteRange> ranges) {
    require_paused();
    // defer_gpu_writes has validated RW data and coalesced these intervals.
    // A single cached tag grants access to the entire guest page. Evict
    // even partial overlaps, including an outstanding virtual ticket.
    gpu_ranges.assign(ranges.begin(), ranges.end());
    data_epoch = next_epoch();
    for (auto& entry : tlb)
        if (entry.tag && gpu_page(entry.tag)) entry = {};
}

uint8_t* FexMemory::fill(uint64_t address, uint64_t size, unsigned required, unsigned forbidden) const {
#ifdef PS5_ARM_MEMORY_STATS
    if (native_stats) ++native_stats->fills;
#endif
    if (size > UINT64_MAX - address) return nullptr;
    auto& region = cache[address / page % cache.size()];
    if (!region || address < region->start || address - region->start >= region->permissions.size() * page) {
#ifdef PS5_ARM_MEMORY_STATS
        if (native_stats) ++native_stats->region_searches;
#endif
        auto it = regions.upper_bound(address);
        if (it == regions.end() || it->second.start > address) return nullptr;
        region = &it->second;
    }
    const auto offset = address - region->start;
    if (size > region->permissions.size() * page - offset) return nullptr;
    const auto last = (offset + size - 1) / page;
    for (auto i = offset / page; i <= last; ++i) {
        // No alias or narrower access can republish a pending page. Only
        // Unicorn's ordinary byte-range hooks may service these operands.
        if (!gpu_ranges.empty() && gpu_page(region->start + i * page)) return nullptr;
        const auto flags = region->permissions[i];
        if ((flags & required) != required || (flags & forbidden)) return nullptr;
    }
    const auto base = address - address % page;
    tlb[address / page % tlb.size()] = {
        base | region->permissions[offset / page], region->bytes + (base - region->start)};
    return region->bytes + offset;
}
}
