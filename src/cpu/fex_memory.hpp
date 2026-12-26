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
        bool uniform{true};
        Region(uint64_t address, uint64_t size, unsigned elf);
        ~Region();
        Region(const Region&) = delete;
        Region& operator=(const Region&) = delete;
    };

    // Exclusive ends. Distinct adjacent allocations are never treated as
    // one host object, even if they happen to have adjacent host pointers.
    std::map<uint64_t, Region> regions;
    mutable std::array<const Region*, 256> cache{};
    // Guest page base plus raw ELF permissions in the low bits. A zero
    // tag cannot authorize any access, including a fetch at address zero.
    struct Translation {
        uint64_t tag{};
        uint8_t* host{};
    };
    mutable std::array<Translation, 256> tlb{};
    // Sorted, disjoint byte ranges copied at a paused-engine boundary.
    std::vector<GpuWriteRange> gpu_ranges;
    static constexpr uint64_t read_only = uint64_t{1} << 63;
    static uint64_t next_epoch();
    uint64_t data_epoch{next_epoch()};
    uint64_t code_epoch{data_epoch};
    uint8_t* fill(uint64_t address, uint64_t size, unsigned required, unsigned forbidden) const;
    uint8_t* translated(uint64_t address, uint64_t size, unsigned required, unsigned forbidden) const {
        const auto offset = address % page;
        const auto& entry = tlb[address / page % tlb.size()];
        const auto mask = ~(page - 1) | required | forbidden;
        if (size <= page - offset && (entry.tag & mask) == ((address - offset) | required))
            return entry.host + offset;
        return nullptr;
    }
    uint8_t* resolve(uint64_t address, uint64_t size, unsigned required, unsigned forbidden) const {
        if (!size || !required || required > 7) return nullptr;
        if (auto* p = translated(address, size, required, forbidden)) return p;
        return fill(address, size, required, forbidden);
    }
public:
    // Windows cache a borrowed slice of one host allocation. The owner
    // changes the epoch at paused-engine boundaries, so a retained window
    // can survive a call to a service but cannot retain stale permissions.
    class Window {
        uint64_t start{}, size{};
        uint8_t* host{};
        uint64_t grant{}; // The high bit narrows this grant to reads.
        uint8_t* refill(FexMemory&, uint64_t, unsigned, bool);
    public:
        // Borrow a previously checked writable range only until the
        // current engine dispatch returns. All permission changes, GPU
        // fences and rollbacks run at paused-engine boundaries.
        template<class Visitor> void borrow_writable(const FexMemory& owner, Visitor visit) const {
            if (grant == owner.data_epoch) visit(start, size, host);
        }
        // Borrow only for this operation. access<false> grants reads only.
        template<bool Write>
        [[nodiscard]] uint8_t* access(FexMemory& memory, uint64_t address, unsigned width) {
            const auto offset = address - start;
            if ((Write ? grant : grant & ~read_only) == memory.data_epoch &&
                width && width <= size && offset <= size - width)
                return host + offset;
            return refill(memory, address, width, Write);
        }
    };
    uint64_t text_epoch() const { return code_epoch; }
    void bump_text_epoch() { code_epoch = next_epoch(); }

    // Read-only for the lifetime of one ExecuteThread call. No guest
    // address or guest code can choose the table's backing address.
    uintptr_t checked_table() const {
        static_assert(page == 4096 && sizeof(Translation) == 16 &&
                      offsetof(Translation, host) == 8 && sizeof(tlb) == 4096);
        return reinterpret_cast<uintptr_t>(tlb.data());
    }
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
    void fence_gpu_pages(std::span<const GpuWriteRange> ranges);
    void release_gpu_pages() {
        if (!gpu_ranges.empty()) data_epoch = next_epoch();
        gpu_ranges.clear();
    }
    bool has_gpu_fences() const { return !gpu_ranges.empty(); }
    bool gpu_page(uint64_t address) const;
    [[nodiscard]] uint8_t* lookup(uint64_t address, uint64_t size, unsigned elf) const {
        // Executable writes must take the invalidating backend path.
        if ((elf & 3) == 3) return nullptr;
        return resolve(address, size, elf, elf & 2 ? 1 : 0);
    }
    // Privileged Engine::read only, after GPU synchronization. Prefer an
    // ordinary readable translation. On a miss, a cached execute-only page
    // can supply live instruction bytes without granting data TLB access.
    // A cold page still takes the original fill and text fallback.
    [[nodiscard]] const uint8_t* host_read(uint64_t address, uint64_t size, bool& privileged) const {
        privileged = false;
        constexpr uint64_t limit = uint64_t{1} << 47;
        if (!size || address >= limit || size > limit - address) return nullptr;
        if (auto* p = translated(address, size, 4, 0)) return p;
        if (size <= page - address % page) {
            const auto* region = cache[address / page % cache.size()];
            if (region && address >= region->start) {
                const auto offset = address - region->start;
                if (offset / page < region->permissions.size() && region->permissions[offset / page] == 1) {
                    privileged = true;
                    return region->bytes + offset;
                }
            }
        }
        return fill(address, size, 4, 0);
    }
    // Aligned pointer chasing must exclude all executable storage, including
    // readable text. Partial, hooked tails have no published backing here.
    [[nodiscard]] const uint8_t* ordinary_read(uint64_t address, uint64_t size) const {
        return resolve(address, size, 4, 1);
    }
    // A guest read-only page cannot be updated by a guest store or
    // submitted GPU write. Host publication occurs on the engine owner
    // outside this dispatch. Never retain the value across executions.
    [[nodiscard]] bool read_only_data(uint64_t address, uint64_t size) const {
        return size <= page - address % page && resolve(address, size, 4, 3);
    }
    // Instruction fetch must not replace a data TLB entry immediately
    // after a checked fault refilled the same direct-mapped slot. Mappings
    // are stable, and this cache is cleared on unpublished map rollback.
    [[nodiscard]] const uint8_t* text(uint64_t pc) const {
        auto& region = cache[pc / page % cache.size()];
        if (!region || pc < region->start || (pc - region->start) / page >= region->permissions.size()) {
            const auto it = regions.upper_bound(pc);
            if (it == regions.end() || pc < it->second.start) return nullptr;
            region = &it->second;
        }
        const auto offset = pc - region->start;
        if ((region->permissions[offset / page] & 3) != 1) return nullptr;
        return region->bytes + offset;
    }
    [[nodiscard]] bool immutable(uint64_t address, uint64_t size) const {
        return resolve(address, size, 1, 2) != nullptr;
    }
};

// The caller must destroy the engine before its borrowed memory.
std::unique_ptr<Engine> shared_unicorn(FexMemory&);
}
