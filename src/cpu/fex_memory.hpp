#pragma once

#include "ps5/cpu.hpp"
#include "cold_mutations.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <map>
#include <optional>
#include <vector>
#ifdef PS5_ARM_MEMORY_STATS
#include <time.h>
#include <unordered_map>
#endif

namespace ps5::cpu {
struct GpuLease;
namespace arm_native { class WindowCache; }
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
        struct Access {
            uint64_t accesses{}, validations{}, refills{}, denials{}, bytes{};
            void payload(unsigned width) {
                ++accesses;
                bytes += width;
            }
        } stack, fixed, affine, arbitrary, proven, pages; // proven ⊆ affine, pages ⊆ fixed.
        // Partition of arbitrary. Keys come exclusively from generated code.
        enum class Kind { indexed, replacing, fixed, stack, object, changing, first, other, count };
        using Breakdown = std::array<Access, static_cast<size_t>(Kind::count)>;
        Breakdown dynamic{}, arena_dynamic{};
        Access arena_fixed{};
        std::unordered_map<uint64_t, uint64_t> previous;
        std::unordered_map<unsigned, Breakdown> graphs, arena_graphs;
        struct StackChecks {
            uint64_t single{}, grouped{}, probes{};
        } sp, bp;
        uint64_t validation_ns{};
        uint64_t charges{}, direct_hits{}, direct_misses{}, stack_hits{}, stack_misses{};
        uint64_t window_hits{}, window_misses{}, window_failures{}, stack_window_hits{};
        uint64_t ordinary4{}, ordinary8{}, ordinary_fills{}, ordinary_failures{};
        uint64_t fills{}, region_searches{};
    };
    // Bound only by the exclusive owner during native block execution.
    NativeStats* native_stats{};
    uint64_t invalidation_ns{};
    struct Invalidation {
        uint64_t& elapsed;
        uint64_t start{clock_gettime_nsec_np(CLOCK_UPTIME_RAW)};
        ~Invalidation() { elapsed += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start; }
    };
    // Diagnostic snapshot of the paused owner's current mappings. No
    // reservation or borrowed pointer escapes the probe.
    struct ArenaActivity {
        uint64_t maps{}, unmaps{}, rollbacks{}, protects{}, fences{}, releases{}, watches{};
        uint64_t write_ranges{}, read_ranges{};
        bool requested{}, reserved{};
        uint64_t reserve_ns{}, admitted{}, admitted_bytes{}, failures{}, rights_ns{};
        int64_t rss_before{-1}, rss_reserved{-1};
        void report(uint64_t sequence) const;
    } arena_activity;
    struct ArenaProbe {
        uint64_t extent{}, mapped{}, spans{}, occupied{}, partial{}, mixed{}, split{}, gpu_only_pages{};
        struct Trial {
            uint64_t reserved{}, reservations{}, reserve_ns{}, released{};
            int64_t rss_before{-1}, rss_reserved{-1};
            int error{};
        };
        std::array<Trial, 2> contiguous{}, segmented{};
        void report() const;
    };
    [[nodiscard]] ArenaProbe probe_arena() const;
private:
#endif
    static constexpr uint64_t page = 4096;
    struct Arena;
    std::shared_ptr<Arena> arena;
    // Unicorn borrows direct pointers into a demand-paged anonymous mapping.
    // Slices of it can share a 16 KiB host page even after a 4 KiB unmap.
    struct Allocation {
        const uint64_t host_length;
        // Zero until first registration. A protection change revokes all
        // leases, while transient page fences only revoke CPU grants.
        uint64_t generation{};
        std::vector<uint8_t> flags;
        uint8_t* base;
        std::shared_ptr<Arena> reservation;
        // Nonzero only for whole, device-only views of one allocation.
        size_t alias_views{};
        Allocation(uint64_t address, uint64_t size, unsigned elf, const std::shared_ptr<Arena>&);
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
        Region(uint64_t address, uint64_t size, unsigned elf, const std::shared_ptr<Arena>&);
        Region(uint64_t address, const Region& device)
            : start(address), owner(device.owner), permissions(device.permissions), bytes(device.bytes) {}
        Region(const Region& source, uint64_t address, uint64_t end);
        Region(const Region&) = delete;
        Region& operator=(const Region&) = delete;
    };

    // These rights belong to the exclusive engine owner. Lease destruction
    // can run on another thread and touches only Arena occupancy.
    struct Rights {
        static constexpr uint64_t extent = 1ull << 31, granule = 16384;
        static constexpr uint8_t fence = 8, watch = 16;
        uint8_t* base{};
        std::array<uint8_t, extent / granule> tags{};
        // One whole private read-only guest page. Only the candidate
        // address survives revocation while publication is pending.
        uint64_t candidate{extent};
        struct Segment {
            uint64_t start{extent};
            uint8_t* host{};
        } segment;
        bool overlaps(uint64_t address, uint64_t size) const {
            return candidate != extent && candidate >= address && candidate - address < size;
        }
        std::span<uint8_t> touched(uint64_t address, uint64_t size);
        void update(uint64_t address, uint64_t size, const Region* region);
        void mark(std::span<const GpuWriteRange>, uint8_t mask, bool deny);
    };
    std::unique_ptr<Rights> rights;
    void refresh_segment();
    void replace_ranges(std::vector<GpuWriteRange>&, std::span<const GpuWriteRange>, uint8_t mask);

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
    std::vector<GpuWriteRange> gpu_ranges, watched_reads;
    static bool covers_page(std::span<const GpuWriteRange>, uint64_t address);
    bool watched_page(uint64_t address) const {
        return !watched_reads.empty() && covers_page(watched_reads, address);
    }
    static constexpr uint64_t read_only = uint64_t{1} << 63;
    static uint64_t next_epoch();
    uint64_t data_epoch{next_epoch()};
    uint64_t code_epoch{data_epoch};
    std::shared_ptr<cold::Mutations> mutations;
    template<bool Host = false> uint8_t* fill(uint64_t address, uint64_t size, unsigned required, unsigned forbidden) const;
    uint8_t* resolve(uint64_t address, uint64_t size, unsigned required, unsigned forbidden,
                     uint64_t* fills=nullptr) const {
        if (!size || !required || required > 7) return nullptr;
        const auto offset = address % page;
        const auto& entry = tlb[address / page % tlb.size()];
        const auto mask = ~(page - 1) | required | forbidden;
        if (size <= page - offset && (entry.tag & mask) == ((address - offset) | required))
            return entry.host + offset;
#ifdef PS5_ARM_MEMORY_STATS
        if (native_stats && required == 4 && forbidden == 1) ++native_stats->ordinary_fills;
#endif
        if (fills) ++*fills;
        return fill(address, size, required, forbidden);
    }
public:
    // Windows cache a borrowed slice of one host allocation. The owner
    // changes the epoch at paused-engine boundaries, so a retained window
    // can survive a call to a service but cannot retain stale permissions.
    class Window {
        friend class arm_native::WindowCache;
        bool current(const FexMemory& memory) const {
            return (grant & ~read_only) == memory.data_epoch;
        }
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
    public:
        // Borrow a previously checked writable range only until the
        // current engine dispatch returns. All permission changes, GPU
        // fences and rollbacks run at paused-engine boundaries.
        template<class Visitor> void borrow_writable(const FexMemory& owner, Visitor visit) const {
            if (grant == owner.data_epoch) visit(start, size, host);
        }
        // The cold owner keeps read-only and writable grants separate.
        // A read proof may span pages with different write permissions.
        // Its extent is valid only for reads within this exclusive run.
        template<class Visitor> void borrow_current(const FexMemory& owner, Visitor visit) const {
            if (current(owner))
                visit(start, size, host, grant == owner.data_epoch);
        }
        // Borrow only for this operation. access<false> grants reads only.
        template<bool Write>
        [[nodiscard]] uint8_t* access(FexMemory& memory, uint64_t address, unsigned width,
                                      uint64_t* refills=nullptr) {
            if (auto* p = probe<Write>(memory, address, width)) return p;
            return miss<Write>(memory, address, width, refills);
        }
    private:
        template<bool Write>
        uint8_t* probe(FexMemory& memory, uint64_t address, unsigned width) const {
            auto* result = hit<Write>(memory, address, width);
#ifdef PS5_ARM_MEMORY_STATS
            if (result && memory.native_stats) ++memory.native_stats->window_hits;
#endif
            return result;
        }
        template<bool Write>
        uint8_t* miss(FexMemory& memory, uint64_t address, unsigned width, uint64_t* refills) {
            if (refills) ++*refills;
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
    std::shared_ptr<const cold::Mutations> trace_mutations() {
        if (!mutations) mutations = std::make_shared<cold::Mutations>();
        return mutations;
    }
    void bump_text_epoch(cold::Mutation cause = cold::Mutation::unknown, uint64_t start = 0, uint64_t size = 0) {
        code_epoch = next_epoch();
        if (mutations) mutations->record(cause, start, size);
    }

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
    // Before publishing any mappings. Failure leaves ordinary backing enabled.
    bool reserve_arena();
    uint64_t mapped_bytes() const { return live_bytes; }
    FexMemory(const FexMemory&) = delete;
    FexMemory& operator=(const FexMemory&) = delete;
private:
    const Region* shareable_region(uint64_t address, uint64_t size, bool write) const;
    uint8_t* map_region(uint64_t address, uint64_t size, unsigned flags);
    void unmap(uint64_t address, uint64_t size, const std::function<void()>& detach, bool module);
public:
    // Paused owner only. Retention protects the reservation, not permission
    // or contents. Reacquire after mapping changes. No live GPU submission.
    struct SharedSpan {
        std::shared_ptr<const void> owner;
        uint64_t generation;
        uint8_t* base;
        uint64_t host_length, guest_length, offset, size;
        unsigned permissions;
    };
    [[nodiscard]] std::optional<SharedSpan> shared_span(uint64_t address, uint64_t size, bool write) const;
    // Compare metadata without granting a new pointer into a fenced region.
    [[nodiscard]] bool current_span(const GpuLease&, bool write) const;
    uint8_t* map(uint64_t address, uint64_t size, unsigned elf);
    uint8_t* map_gpu_only(uint64_t address, uint64_t size) {
        return map_region(address, size, gpu_only);
    }
    bool has_gpu_aliases() const { return alias_groups != 0; }
    bool overlaps_gpu_alias(uint64_t address, uint64_t size) const;
    bool map_gpu_alias(uint64_t address, uint64_t source, uint64_t size);
    bool unmap_gpu_aliases(std::span<const uint64_t> addresses, uint64_t size,
                           const std::function<void()>& detach);
    // Rollback only, before the backing was accepted by uc_mem_map_ptr.
    void discard_unpublished(uint64_t address, uint64_t size);
    // Paused owner only. Stage fragments before calling the backing consumer.
    // The consumer must remove its own references before returning.
    void unmap_data(uint64_t address, uint64_t size, const std::function<void()>& detach) {
        unmap(address, size, detach, false);
    }
    void unmap_module_segment(uint64_t address, uint64_t size, const std::function<void()>& detach) {
        unmap(address, size, detach, true);
    }
    // Internal protection tag, never an ELF map permission. No R/W/X
    // bits, but unlike a guard page this data remains mutable by its owner.
    static constexpr unsigned gpu_only = 8;
    void protect(uint64_t address, uint64_t size, unsigned elf);
    // Paused owner only. Replace the sorted, disjoint observation ranges.
    // Guest accesses fall back to byte-range hooks even after retirement.
    void watch_gpu_reads(std::span<const GpuWriteRange> sorted_union);
    void fence_gpu_pages(std::span<const GpuWriteRange> ranges);
    void release_gpu_pages();
    bool has_gpu_fences() const { return !gpu_ranges.empty(); }
    // A checked protection interval may cover only part of a complete
    // allocation. Never register a lease or change its generation here.
    struct CheckpointRegion {
        uint64_t start{}, end{};
        const char* refusal{};
    };
    const char* checkpoint_hazard() const {
        if (has_gpu_aliases()) return "alias";
        if (has_gpu_fences()) return "gpu_fence";
        if (!watched_reads.empty()) return "read_watch";
        return nullptr;
    }
    CheckpointRegion checkpoint_region(uint64_t start, uint64_t end, unsigned flags) const {
        if (auto reason = checkpoint_hazard()) return {.refusal=reason};
        const auto it = regions.upper_bound(start);
        if (it == regions.end() || start < it->second.start) return {.refusal="missing"};
        const auto& r = it->second;
        if (end <= start || end > it->first || (start | end) % page) return {.refusal="partial"};
        if (r.bytes != r.owner->base || r.owner->flags.size() * page != it->first - r.start)
            return {.refusal="extent"};
        if (r.owner.use_count() != 1) return {.refusal="retained"};
        const auto pages = r.permissions.subspan((start - r.start) / page, (end - start) / page);
        if (!std::ranges::all_of(pages, [flags](auto grant) { return grant == flags; }))
            return {.refusal="grants"};
        return {r.start, it->first};
    }
    bool gpu_page(uint64_t address) const;
    // Independent of cached grants and TLB state. Only used by asserts.
    const uint8_t* check_direct(uint64_t address, unsigned size, bool write) const {
        constexpr uint64_t end = 1ull << 47;
        if (!size || address >= end || size > end - address) return nullptr;
        const auto it = regions.upper_bound(address);
        if (it == regions.end() || address < it->second.start || size > it->first - address)
            return nullptr;
        const auto& r = it->second;
        const auto offset = address - r.start;
        for (auto i = offset / page; i <= (offset + size - 1) / page; ++i) {
            const auto bits = r.permissions[i];
            if ((bits != 6 && (write || bits != 4)) || gpu_page(r.start + i * page) ||
                watched_page(r.start + i * page))
                return nullptr;
        }
        return r.bytes + offset;
    }
    // One immediate scalar/vector operation on the exclusive dispatch
    // owner. Never retain across a callback, worker handoff or side exit.
    // Any refusal must retry through the existing checked path.
    template<bool Write>
    [[nodiscard, gnu::always_inline]] uint8_t* arena_access(uint64_t address, unsigned width) const {
        if (!rights || address >= Rights::extent || !width ||
            width > Rights::granule - address % Rights::granule) return nullptr;
        // A validated one-page read needs only a single unsigned range
        // comparison at constant widths. An empty grant starts at extent.
        if constexpr (!Write) {
            const auto& segment = rights->segment;
            const auto offset = address - segment.start;
            if (width <= page && offset <= page - width) {
                auto* p = segment.host + offset;
                assert(check_direct(address, width, false) == p);
                return p;
            }
        }
        const auto tag = rights->tags[address / Rights::granule];
        if (tag != 6 && (Write || tag != 4)) return nullptr;
        auto* p = rights->base + address;
        assert(check_direct(address, width, Write) == p);
        return p;
    }
    [[nodiscard]] uint8_t* lookup(uint64_t address, uint64_t size, unsigned elf) const {
        // Executable writes must take the invalidating backend path.
        if ((elf & 3) == 3) return nullptr;
        return resolve(address, size, elf, elf & 2 ? 1 : 0);
    }
    // Host validation and transfers never publish watched guest grants.
    [[nodiscard]] uint8_t* host_lookup(uint64_t address, uint64_t size, unsigned elf) const {
        if (watched_reads.empty()) return lookup(address, size, elf);
        if (!size || !elf || elf > 7 || (elf & 3) == 3) return nullptr;
        return fill<true>(address, size, elf, elf & 2 ? 1 : 0);
    }
    // Aligned pointer chasing must exclude all executable storage, including
    // readable text. Partial, hooked tails have no published backing here.
    [[nodiscard]] const uint8_t* ordinary_read(uint64_t address, uint64_t size,
                                               uint64_t* fills=nullptr) const {
        return resolve(address, size, 4, 1, fills);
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
private:
    size_t alias_groups{};
};

}
