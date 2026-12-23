#include "fex_memory.hpp"
#include <algorithm>
#include <sys/mman.h>

namespace ps5::cpu {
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

uintptr_t FexMemory::enable_host_ram() {
    static_assert(sizeof(Window) == 16 && offsetof(Window, bias) == 8 && sizeof(uintptr_t) == 8);
    if (!windows) {
        windows = std::make_unique<Windows>();
        for (const auto& [end, region] : regions) {
            for (auto pos = region.start; end - pos >= window_size; pos += window_size) {
                const auto delta = (-pos) % window_size;
                if (end - pos < window_size + delta) break;
                publish_window(region, pos + delta);
            }
        }
    }
    return reinterpret_cast<uintptr_t>(windows->data());
}

size_t FexMemory::host_window_count() const {
    return windows ? std::count_if(windows->begin(), windows->end(),
        [](const Window& w) { return w.base != UINT64_MAX; }) : 0;
}

void FexMemory::publish_window(const Region& region, uint64_t base) const {
    const uint64_t size = region.permissions.size() * page;
    if (base < region.start || size < window_size || base - region.start > size - window_size) return;
    auto& window = (*windows)[base / window_size % windows->size()];
    if (window.base == base) return;
    const auto offset = base - region.start;
    for (uint64_t pos = 0; pos < window_size; pos += page) {
        if (region.permissions[(offset + pos) / page] != 6 ||
            (!gpu_ranges.empty() && gpu_page(base + pos))) return;
    }
    // Unsigned subtraction, undone by ARM64 ADD only after the complete
    // 64 KiB guest tag matched, including all high bits.
    window = {base, reinterpret_cast<uintptr_t>(region.bytes + offset) - base};
}

void FexMemory::revoke_windows(uint64_t address, uint64_t size) {
    if (!windows || !size) return;
    const auto first = address / window_size;
    const auto last = (address + size - 1) / window_size;
    for (auto index = first; index <= last; ++index) {
        auto& w = (*windows)[index % windows->size()];
        if (w.base == index * window_size) w = {};
    }
}

uint8_t* FexMemory::map(uint64_t address, uint64_t size, unsigned elf) {
    if (!size || (address | size) % page || size > UINT64_MAX - address || elf > 7)
        throw std::invalid_argument("invalid_mapping");
    auto next = regions.upper_bound(address);
    if (next != regions.end() && next->second.start < address + size)
        throw std::runtime_error("overlapping_guest_mapping");
    auto& region = regions.try_emplace(next, address + size, address, size, elf)->second;
    if (windows && elf == 6 && size >= window_size) {
        for (auto offset = (-address) % window_size; offset <= size - window_size; offset += window_size)
            publish_window(region, address + offset);
    }
    return region.bytes;
}

void FexMemory::discard_unpublished(uint64_t address, uint64_t size) {
    auto it = regions.find(address + size);
    if (it == regions.end() || it->second.start != address)
        throw std::logic_error("invalid_mapping_rollback");
    tlb.fill({});
    cache.fill(nullptr);
    revoke_windows(address, size);
    regions.erase(it);
}

void FexMemory::protect(uint64_t address, uint64_t size, unsigned elf) {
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
            revoke_windows(address, size);
        }
        auto pos = address;
        for (auto it = first; pos < end; ++it) {
            if (it == regions.end() || it->second.start > pos)
                throw std::invalid_argument("invalid_data_range");
            auto& region = it->second;
            auto next = std::min(end, it->first);
            const auto lo = region.permissions.begin() + (pos - region.start) / page;
            const auto hi = region.permissions.begin() + (next - region.start) / page;
            if (commit) std::fill(lo, hi, static_cast<uint8_t>(elf));
            else if (!std::all_of(lo, hi, [](auto f) { return f == 4 || f == 6; }))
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
    // defer_gpu_writes has validated RW data and coalesced these intervals.
    // A single cached tag grants access to the entire guest page. Evict
    // even partial overlaps, including an outstanding virtual ticket.
    gpu_ranges.assign(ranges.begin(), ranges.end());
    if (windows)
        for (const auto& range : ranges) revoke_windows(range.address, range.size);
    for (auto& entry : tlb)
        if (entry.tag && gpu_page(entry.tag)) entry = {};
}

uint8_t* FexMemory::fill(uint64_t address, uint64_t size, unsigned required, unsigned forbidden) const {
    if (size > UINT64_MAX - address) return nullptr;
    auto& region = cache[address / page % cache.size()];
    if (!region || address < region->start || address - region->start >= region->permissions.size() * page) {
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
    // A miss after a protection change or GPU release may republish the
    // window only after rechecking the full region and all sixteen pages.
    if (windows) publish_window(*region, address - address % window_size);
    const auto base = address - address % page;
    tlb[address / page % tlb.size()] = {
        base | region->permissions[offset / page], region->bytes + (base - region->start)};
    return region->bytes + offset;
}
}
