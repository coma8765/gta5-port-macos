#pragma once

#include "ps5/cpu.hpp"
#include <array>
#include <map>
#include <stdexcept>
#include <vector>

namespace ps5::cpu {

#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
namespace arm_native { class DispatchWindows; }
#endif

// Owned by one engine thread. Guest addresses are never host addresses.
// All native accesses must first check their full width and ELF permissions.
// A null result requires a precise side exit before touching memory.
class FexMemory final {
#ifdef PS5_ARM_MEMORY_STATS
public:
    struct NativeStats {
        uint64_t charges{}, direct_hits{}, direct_misses{}, stack_hits{}, stack_misses{};
        uint64_t window_hits{}, window_misses{}, window_failures{}, stack_window_hits{};
        uint64_t ordinary4{}, ordinary8{}, ordinary_fills{}, ordinary_failures{};
        uint64_t fills{}, region_searches{};
    };
    // Bound only by the exclusive owner during native block execution.
    NativeStats* native_stats{};
private:
#endif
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
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
    friend class arm_native::DispatchWindows;
    bool dispatch_active{};
#endif
    uint8_t* fill(uint64_t address, uint64_t size, unsigned required, unsigned forbidden) const;
    uint8_t* resolve(uint64_t address, uint64_t size, unsigned required, unsigned forbidden) const {
        if (!size || !required || required > 7) return nullptr;
        const auto offset = address % page;
        const auto& entry = tlb[address / page % tlb.size()];
        const auto mask = ~(page - 1) | required | forbidden;
        if (size <= page - offset && (entry.tag & mask) == ((address - offset) | required))
            return entry.host + offset;
#ifdef PS5_ARM_MEMORY_STATS
        if (native_stats && required == 4 && forbidden == 1) ++native_stats->ordinary_fills;
#endif
        return fill(address, size, required, forbidden);
    }
public:
    // Check before mutating either backend, including any pending GPU callback.
    void require_paused() const {
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
        if (dispatch_active) throw std::logic_error("active_native_dispatch");
#endif
    }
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
            return probe<Write, false>(memory, address, width);
        }
    private:
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
        friend class arm_native::DispatchWindows;
#endif
        template<bool Write, bool Bound>
        uint8_t* probe(FexMemory& memory, uint64_t address, unsigned width) {
            const auto offset = address - start;
            const bool allowed = Bound ? (!Write || !(grant & read_only))
                                       : (Write ? grant : grant & ~read_only) == memory.data_epoch;
            if (allowed && width && width <= size && offset <= size - width) {
#ifdef PS5_ARM_MEMORY_STATS
                if (memory.native_stats) ++memory.native_stats->window_hits;
#endif
                return host + offset;
            }
            auto* p = refill(memory, address, width, Write);
#ifdef PS5_ARM_MEMORY_STATS
            if (auto* s = memory.native_stats) {
                ++s->window_misses;
                if (!p) ++s->window_failures;
            }
#endif
            return p;
        }
    };
    uint64_t text_epoch() const { return code_epoch; }
    void bump_text_epoch() { require_paused(); code_epoch = next_epoch(); }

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
        require_paused();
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
