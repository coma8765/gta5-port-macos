#pragma once

#include "ps5/cpu.hpp"
#include <array>
#include <map>
#include <vector>

namespace ps5::cpu {

// Owned by one engine thread. Guest addresses are never host addresses.
// All native accesses must first check their full width and ELF permissions.
// A null result requires a precise side exit before touching memory.
class FexMemory final {
    static constexpr uint64_t page = 4096;
    struct Region {
        uint64_t start;
        std::vector<uint8_t> permissions;
        uint8_t* bytes;
        Region(uint64_t address, uint64_t size, unsigned elf);
        ~Region();
        Region(const Region&) = delete;
        Region& operator=(const Region&) = delete;
    };

    // Exclusive ends. Distinct adjacent allocations are never treated as
    // one host object, even if they happen to have adjacent host pointers.
    std::map<uint64_t, Region> regions;
    mutable std::array<const Region*, 256> cache{};
    const Region* resolve(uint64_t address, uint64_t size, unsigned required, unsigned forbidden) const;
public:
    template<class Visitor> void executable_regions(Visitor visit) const {
        for (const auto& [end, region] : regions)
            if ((region.permissions.front() & 3) == 1)
                visit(region.start, std::span<const uint8_t>(region.bytes, end - region.start));
    }
    FexMemory() = default;
    FexMemory(const FexMemory&) = delete;
    FexMemory& operator=(const FexMemory&) = delete;
    uint8_t* map(uint64_t address, uint64_t size, unsigned elf);
    // Rollback only, before the backing was accepted by uc_mem_map_ptr.
    void discard_unpublished(uint64_t address, uint64_t size);
    void protect(uint64_t address, uint64_t size, unsigned elf);
    [[nodiscard]] uint8_t* lookup(uint64_t address, uint64_t size, unsigned elf) const;
    [[nodiscard]] bool immutable(uint64_t address, uint64_t size) const;
};

// The caller must destroy the engine before its borrowed memory.
std::unique_ptr<Engine> shared_unicorn(FexMemory&);
}
