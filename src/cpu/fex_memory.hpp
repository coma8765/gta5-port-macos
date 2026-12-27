#pragma once

#include "ps5/cpu.hpp"
#include <array>
#include <cstring>
#include <map>
#include <vector>

namespace ps5::cpu {
#ifdef PS5_ARM_WINDOW_REPLAY
namespace arm_native { class WindowReplay; }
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
    // Unicorn borrows direct pointers into a demand-paged anonymous mapping.
    // Slices of it can share a 16 KiB host page even after a 4 KiB unmap.
    struct Allocation {
        std::vector<uint8_t> flags;
        uint8_t* base;
        Allocation(uint64_t size, unsigned elf);
        ~Allocation();
        Allocation(const Allocation&) = delete;
        Allocation& operator=(const Allocation&) = delete;
    };
    struct Region {
        uint64_t start;
        std::shared_ptr<Allocation> owner;
        std::span<uint8_t> permissions;
        uint8_t* bytes;
        bool uniform{true};
        Region(uint64_t address, uint64_t size, unsigned elf);
        Region(const Region& source, uint64_t address, uint64_t end);
        Region(const Region&) = delete;
        Region& operator=(const Region&) = delete;
    };

    // Exclusive ends. Distinct adjacent allocations are never treated as
    // one host object, even if they happen to have adjacent host pointers.
    std::map<uint64_t, Region> regions;
    const uint64_t mapping_budget;
    uint64_t live_bytes{};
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
    // Windows cache a borrowed slice of one host allocation. The owner
    // changes the epoch at paused-engine boundaries, so a retained window
    // can survive a call to a service but cannot retain stale permissions.
    class Window {
        uint64_t start{}, size{};
        uint8_t* host{};
        uint64_t grant{}; // The high bit narrows this grant to reads.
        uint8_t* refill(FexMemory&, uint64_t, unsigned, bool);
        template<bool Write>
        [[gnu::always_inline]] uint8_t* hit(const FexMemory& memory, uint64_t address, unsigned width) const {
            const auto offset = address - start;
            if ((Write ? grant : grant & ~read_only) == memory.data_epoch &&
                width && width <= size && offset <= size - width)
                return host + offset;
            return nullptr;
        }
#ifdef PS5_ARM_WINDOW_REPLAY
        friend class arm_native::WindowReplay;
#endif
        // Return in registers. Passing the output by reference across a
        // refill can force a stack slot on every successful inline read.
        struct Scalar { uint64_t value; bool ok; };
        template<unsigned Width>
        [[gnu::noinline, gnu::cold]] Scalar scalar_miss(FexMemory& memory, uint64_t address) {
            const auto* p = refill(memory, address, Width, false);
            if (!p) return {};
            uint64_t value = 0;
            std::memcpy(&value, p, Width);
            return {value, true};
        }
    public:
        // Consume the grant immediately so the hit path need not join
        // the nullable refill result and check it again before loading.
        template<unsigned Width>
        [[nodiscard, gnu::always_inline]] bool read_scalar(FexMemory& memory, uint64_t address,
                                                         uint64_t& out) {
            static_assert(Width == 1 || Width == 2 || Width == 4 || Width == 8);
            if (const auto* p = hit<false>(memory, address, Width)) {
                uint64_t value = 0;
                std::memcpy(&value, p, Width);
                out = value;
                return true;
            }
            const auto result = scalar_miss<Width>(memory, address);
            if (!result.ok) return false;
            out = result.value;
            return true;
        }
        // Borrow a previously checked writable range only until the
        // current engine dispatch returns. All permission changes, GPU
        // fences and rollbacks run at paused-engine boundaries.
        template<class Visitor> void borrow_writable(const FexMemory& owner, Visitor visit) const {
            if (grant == owner.data_epoch) visit(start, size, host);
        }
        // Borrow only for this operation. access<false> grants reads only.
        template<bool Write>
        [[nodiscard]] uint8_t* access(FexMemory& memory, uint64_t address, unsigned width) {
            if (auto* result = hit<Write>(memory, address, width)) {
#ifdef PS5_ARM_MEMORY_STATS
                if (memory.native_stats) ++memory.native_stats->window_hits;
#endif
                return result;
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
    explicit FexMemory(uint64_t byte_limit = 1ull << 47) : mapping_budget(byte_limit) {}
    uint64_t mapped_bytes() const { return live_bytes; }
    FexMemory(const FexMemory&) = delete;
    FexMemory& operator=(const FexMemory&) = delete;
    uint8_t* map(uint64_t address, uint64_t size, unsigned elf);
    // Rollback only, before the backing was accepted by uc_mem_map_ptr.
    void discard_unpublished(uint64_t address, uint64_t size);
    // Paused owner only. Stage fragments before calling the backing consumer.
    // The consumer must remove its own references before returning.
    void unmap_data(uint64_t address, uint64_t size, const std::function<void()>& detach);
    // Internal protection tag, never an ELF map permission. No R/W/X
    // bits, but unlike a guard page this data remains mutable by its owner.
    static constexpr unsigned gpu_only = 8;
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
    // after a checked fault refilled the same direct-mapped slot. All region
    // pointers are cleared before rollback, removal or splitting.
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
