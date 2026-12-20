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

uint8_t* FexMemory::map(uint64_t address, uint64_t size, unsigned elf) {
    if (!size || (address | size) % page || size > UINT64_MAX - address || elf > 7)
        throw std::invalid_argument("invalid_mapping");
    auto next = regions.upper_bound(address);
    if (next != regions.end() && next->second.start < address + size)
        throw std::runtime_error("overlapping_guest_mapping");
    return regions.try_emplace(next, address + size, address, size, elf)->second.bytes;
}

void FexMemory::discard_unpublished(uint64_t address, uint64_t size) {
    auto it = regions.find(address + size);
    if (it == regions.end() || it->second.start != address)
        throw std::logic_error("invalid_mapping_rollback");
    cache.fill(nullptr);
    regions.erase(it);
}

void FexMemory::protect(uint64_t address, uint64_t size, unsigned elf) {
    if (!size || (address | size) % page || size > UINT64_MAX - address || (elf != 4 && elf != 6))
        throw std::invalid_argument("invalid_data_protection");
    const auto end = address + size;
    const auto first = regions.upper_bound(address);
    // Validate before changing any fragment. No allocations on commit.
    for (bool commit : {false, true}) {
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

const FexMemory::Region* FexMemory::resolve(uint64_t address, uint64_t size,
                                           unsigned required, unsigned forbidden) const {
    if (!size || !required || required > 7 || size > UINT64_MAX - address) return nullptr;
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
        const auto flags = region->permissions[i];
        if ((flags & required) != required || (flags & forbidden)) return nullptr;
    }
    return region;
}

uint8_t* FexMemory::lookup(uint64_t address, uint64_t size, unsigned elf) const {
    // Executable writes must take the invalidating backend path.
    const auto* region = resolve(address, size, elf, elf & 2 ? 1 : 0);
    return region ? region->bytes + (address - region->start) : nullptr;
}

bool FexMemory::immutable(uint64_t address, uint64_t size) const {
    return resolve(address, size, 1, 2) != nullptr;
}
}
