#include "fex_memory.hpp"
#include "gpu_lease.hpp"
#include <algorithm>
#include <atomic>
#include <exception>
#include <cstring>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>
#ifdef PS5_ARM_MEMORY_STATS
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <mach/mach.h>
#include <new>
#endif

namespace ps5::cpu {
#ifdef PS5_ARM_MEMORY_STATS
static int64_t resident() {
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return -1;
    return info.resident_size;
}

FexMemory::ArenaProbe FexMemory::probe_arena() const {
    ArenaProbe result;
    if (regions.empty()) return result;
    result.extent = regions.rbegin()->first;
    result.mapped = live_bytes;
    // Only test simultaneous VA availability. Never replace, alias or
    // copy the storage already borrowed by the CPU, services and GPU.
    using Reservation = std::pair<void*, size_t>;
    std::unique_ptr<Reservation[]> held(new (std::nothrow) Reservation[regions.size()]);
    if (!held) return result;
    const uint64_t mask = getpagesize() - 1;
    result.spans = regions.size();
    // Group occupied guest offsets by prospective host page without walking holes.
    uint64_t current = UINT64_MAX, used = 0;
    unsigned rights = 0;
    bool mixed = false, split = false;
    for (const auto& [end, region] : regions) {
        for (auto at = region.start; at < end; at += page) {
            const auto flags = region.permissions[(at - region.start) / page];
            result.gpu_only_pages += flags == gpu_only;
            if ((at & ~mask) != current) {
                current = at & ~mask;
                ++result.occupied;
                ++result.partial;
                used = 0;
                rights = flags;
                mixed = split = false;
            }
            if (!mixed && flags != rights) {
                ++result.mixed;
                mixed = true;
            }
            if (!split && used && at == region.start) {
                ++result.split;
                split = true;
            }
            used += page;
            if (used == mask + 1) --result.partial;
        }
    }

    auto run = [&](ArenaProbe::Trial& trial, bool contiguous) {
        auto reserve = [&](uint64_t size) {
            if (size > PTRDIFF_MAX - mask) {
                trial.error = EOVERFLOW;
                return false;
            }
            size = (size + mask) & ~mask;
            auto* p = mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p == MAP_FAILED) {
                trial.error = errno;
                return false;
            }
            held[trial.reservations++] = {p, size};
            trial.reserved += size;
            return true;
        };
        trial.rss_before = resident();
        const auto start = std::chrono::steady_clock::now();
        if (contiguous) {
            reserve(result.extent);
        } else {
            for (const auto& [end, region] : regions)
                if (!reserve(end - region.start)) break;
        }
        trial.reserve_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count();
        trial.rss_reserved = resident();
        for (size_t i = 0; i < trial.reservations; ++i)
            trial.released += munmap(held[i].first, held[i].second) == 0;
    };
    for (size_t i = 0; i < result.contiguous.size(); ++i) {
        run(result.contiguous[i], true);
        run(result.segmented[i], false);
    }
    return result;
}

void FexMemory::ArenaProbe::report() const {
    auto print = [&](const Trial& t, size_t round, bool contiguous) {
        std::fprintf(stderr, "ARM_ARENA extent=%llu mapped=%llu host_page=%d zero_based=%d success=%d "
                     "reservations=%llu reserved=%llu reserve_ns=%llu rss_before=%lld rss_reserved=%lld "
                     "round=%zu released=%llu error=%d spans=%llu holes=%llu occupied=%llu partial=%llu "
                     "mixed=%llu split=%llu gpu_only_pages=%llu\n",
                     extent, mapped, getpagesize(), contiguous,
                     !t.error && t.reservations && t.released == t.reservations,
                     t.reservations, t.reserved, t.reserve_ns, t.rss_before, t.rss_reserved,
                     round, t.released, t.error, spans, extent - mapped, occupied, partial,
                     mixed, split, gpu_only_pages);
    };
    for (size_t i = 0; i < contiguous.size(); ++i) {
        print(contiguous[i], i, true);
        print(segmented[i], i, false);
    }
}

void FexMemory::ArenaActivity::report(uint64_t sequence) const {
    std::fprintf(stderr, "ARM_ARENA_ACTIVITY %llu maps=%llu unmaps=%llu rollbacks=%llu "
                 "protects=%llu fences=%llu releases=%llu watches=%llu write_ranges=%llu read_ranges=%llu\n",
                 sequence, maps, unmaps, rollbacks, protects, fences, releases, watches,
                 write_ranges, read_ranges);
    if (requested)
        std::fprintf(stderr, "ARM_RIGHTS %llu %llu\n", sequence, rights_ns);
    if (sequence == 1 && requested)
        std::fprintf(stderr, "ARM_BACKING reserved=%d reserve_ns=%llu rss_before=%lld rss_reserved=%lld "
                     "rss_frame=%lld admitted=%llu admitted_bytes=%llu failures=%llu fallback=%llu\n",
                     reserved, reserve_ns, rss_before, rss_reserved, resident(), admitted,
                     admitted_bytes, failures, maps - admitted);
}
#endif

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
    const bool whole = region.uniform && !memory.has_gpu_fences() && memory.watched_reads.empty();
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

static uint64_t host_extent(uint64_t size) {
    static const uint64_t mask = getpagesize() - 1;
    if (size > PTRDIFF_MAX - mask) throw std::bad_alloc();
    return (size + mask) & ~mask;
}

// One low domain per engine. A GPU lease can outlive both the guest
// mapping and the engine. Synchronize final release with new admissions,
// never with individual memory accesses.
struct FexMemory::Arena {
    static constexpr uint64_t extent = Rights::extent;
    const size_t granule = getpagesize();
    enum State : uint8_t { fresh, busy, dirty };
    std::vector<State> pages = std::vector<State>(extent / granule, fresh);
    std::mutex lock;
    uint8_t* base = static_cast<uint8_t*>(
        mmap(nullptr, extent, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0));

    ~Arena() {
        if (base != MAP_FAILED) munmap(base, extent);
    }

    bool eligible(uint64_t address, uint64_t size, unsigned elf) const {
        return (elf == 4 || elf == 6) && address % granule == 0 && size >= granule &&
               address < extent && size <= extent - address;
    }

    uint8_t* claim(uint64_t address, uint64_t size) {
        std::lock_guard guard(lock);
        auto slots = std::span(pages).subspan(address / granule, size / granule);
        if (std::ranges::find(slots, busy) != slots.end()) return nullptr;
        auto* start = base + address;
        if (mprotect(start, size, PROT_READ | PROT_WRITE)) {
            // A failure may have changed a prefix. Keep the range out of
            // circulation if the OS cannot restore its original protection.
            if (mprotect(start, size, PROT_NONE)) std::ranges::fill(slots, busy);
            return nullptr;
        }
        for (size_t i = 0; i < slots.size(); ++i) {
            if (slots[i] == dirty) std::memset(start + i * granule, 0, granule);
            slots[i] = busy;
        }
        return start;
    }

    void release(uint8_t* start, uint64_t size) {
        std::lock_guard guard(lock);
        // Reclaim is only a hint. Reuse explicitly zeros retired pages.
        madvise(start, size, MADV_FREE);
        if (!mprotect(start, size, PROT_NONE)) {
            auto slots = std::span(pages).subspan((start - base) / granule, size / granule);
            std::ranges::fill(slots, dirty);
        }
    }
};

bool FexMemory::reserve_arena() {
    if (arena || !regions.empty()) return false;
#ifdef PS5_ARM_MEMORY_STATS
    auto& stats = arena_activity;
    stats.requested = true;
    stats.rss_before = resident();
    const auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#endif
    try {
        auto candidate = std::make_shared<Arena>();
        if (candidate->base != MAP_FAILED) {
            if (candidate->granule == Rights::granule) {
                rights = std::make_unique<Rights>();
                rights->base = candidate->base;
            }
            arena = std::move(candidate);
        }
    } catch (const std::bad_alloc&) {
        // Metadata allocation is optional too.
    }
#ifdef PS5_ARM_MEMORY_STATS
    stats.reserve_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    stats.rss_reserved = resident();
    stats.reserved = bool(arena);
#endif
    return bool(arena);
}

std::span<uint8_t> FexMemory::Rights::touched(uint64_t address, uint64_t size) {
    if (address >= extent || !size) return {};
    const auto first = address / granule;
    const auto last = (address + std::min(size, extent - address) - 1) / granule;
    return std::span(tags).subspan(first, last - first + 1);
}

// Recompute entire touched granules even on a single guest-page change.
// Holes and split backing remain denied until a full fresh allocation.
// A mapping change cannot remove an outstanding watch or GPU fence.
void FexMemory::Rights::update(uint64_t address, uint64_t size, const Region* region) {
    auto start = address - address % granule;
    for (auto& tag : touched(address, size)) {
        tag &= fence | watch;
        if (region && region->owner->reservation && start >= region->start &&
            start + granule <= region->start + region->permissions.size() * page) {
            auto flags = region->permissions.subspan((start - region->start) / page, granule / page);
            const auto first = flags.front();
            if ((first == 4 || first == 6) && std::ranges::all_of(flags, [=](auto f) { return f == first; }))
                tag |= first;
        }
        start += granule;
    }
}

void FexMemory::Rights::mark(std::span<const GpuWriteRange> ranges, uint8_t mask, bool deny) {
    for (const auto& r : ranges)
        for (auto& tag : touched(r.address, r.size))
            tag = deny ? tag | mask : tag & ~mask;
}

void FexMemory::refresh_segment() {
    const auto start = rights->candidate;
    if (start == Rights::extent) return;
    rights->segment = {};
    const auto it = regions.find(start + page);
    if (it == regions.end() || it->second.start != start) {
        rights->candidate = Rights::extent;
        return;
    }
    const auto& r = it->second;
    if (r.owner->reservation || r.owner.use_count() != 1 || r.owner->flags.size() != 1 ||
        r.permissions.front() != 4 || gpu_page(start) || watched_page(start)) return;
    rights->segment = {start, r.bytes};
}

void FexMemory::replace_ranges(std::vector<GpuWriteRange>& current,
                               std::span<const GpuWriteRange> next, uint8_t mask) {
    if (rights) {
        // Finish the only fallible step before modifying published rights.
        current.reserve(next.size());
#ifdef PS5_ARM_MEMORY_STATS
        Invalidation timer{arena_activity.rights_ns};
#endif
        rights->segment = {};
        rights->mark(current, mask, false);
        rights->mark(next, mask, true);
    }
    current.assign(next.begin(), next.end());
    // Every unmap, rollback or protection change advances code_epoch.
    // While any GPU restriction is active, isolate each set of ranges.
    // Once both sets are empty, unchanged mappings can reuse their windows.
    data_epoch = gpu_ranges.empty() && watched_reads.empty() ? code_epoch : next_epoch();
    if (rights) refresh_segment();
}

FexMemory::Allocation::Allocation(uint64_t address, uint64_t size, unsigned elf,
                                 const std::shared_ptr<Arena>& arena)
    : host_length(host_extent(size)), flags(size / page, static_cast<uint8_t>(elf)) {
    if (arena && arena->eligible(address, size, elf)) {
        // Claim the full final host page. Only complete guest granules
        // receive rights, and padding never becomes a guest mapping.
        if (auto* p = arena->claim(address, host_length)) {
            reservation = arena;
            base = p;
            return;
        }
    }
    // macOS may round this up to 16 KiB. Only the requested 4 KiB guest
    // pages are visible, and guest code bytes are never host executable.
    auto* p = mmap(nullptr, host_length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) throw std::bad_alloc();
    base = static_cast<uint8_t*>(p);
}

FexMemory::Allocation::~Allocation() {
    if (reservation) reservation->release(base, host_length);
    else munmap(base, host_length);
}

FexMemory::Region::Region(uint64_t address, uint64_t size, unsigned elf,
                         const std::shared_ptr<Arena>& arena)
    : start(address), owner(std::make_shared<Allocation>(address, size, elf, arena)),
      permissions(owner->flags), bytes(owner->base) {}

FexMemory::Region::Region(const Region& source, uint64_t address, uint64_t end)
    : start(address), owner(source.owner),
      permissions(source.permissions.subspan((address - source.start) / page, (end - address) / page)),
      bytes(source.bytes + (address - source.start)), uniform(source.uniform) {}

const FexMemory::Region* FexMemory::shareable_region(
        uint64_t address, uint64_t size, bool write) const {
    constexpr uint64_t limit = 1ull << 47;
    if (!size || address >= limit || size > limit - address) return nullptr;
    const auto it = regions.upper_bound(address);
    if (it == regions.end() || size > it->first - address) return nullptr;
    const auto& r = it->second;
    // Registration wraps the entire allocation. Reject holes and mixed
    // permissions even if the requested slice itself would be accessible.
    const auto length = it->first - r.start;
    if (address < r.start || length != r.owner->flags.size() * page || !r.uniform)
        return nullptr;
    const unsigned elf = r.permissions.front();
    if (elf != 6 && (write || elf != 4)) return nullptr;
    return &r;
}

std::optional<FexMemory::SharedSpan> FexMemory::shared_span(
        uint64_t address, uint64_t size, bool write) const {
    if (has_gpu_fences()) return std::nullopt;
    const auto* r = shareable_region(address, size, write);
    if (!r) return std::nullopt;
    if (rights && rights->candidate == r->start) rights->segment = {};
    auto& allocation = *r->owner;
    if (!allocation.generation) allocation.generation = next_epoch();
    return SharedSpan{r->owner, allocation.generation, r->bytes, allocation.host_length,
                      allocation.flags.size() * page, address - r->start, size, r->permissions.front()};
}

bool FexMemory::current_span(const GpuLease& lease, bool write) const {
    const auto* r = shareable_region(lease.address, lease.size, write);
    if (!r || !lease.generation || r->owner->generation != lease.generation) return false;
    return lease.owner == r->owner && !lease.owner.owner_before(r->owner) &&
           !r->owner.owner_before(lease.owner) && lease.base == r->bytes &&
           lease.offset == lease.address - r->start && lease.host_length == r->owner->host_length &&
           lease.guest_length == r->owner->flags.size() * page && lease.host_length == lease.guest_length;
}

uint8_t* FexMemory::map(uint64_t address, uint64_t size, unsigned elf) {
    if (elf > 7) throw std::invalid_argument("invalid_mapping");
    return map_region(address, size, elf);
}

uint8_t* FexMemory::map_region(uint64_t address, uint64_t size, unsigned elf) {
    if (!size || (address | size) % page || size > UINT64_MAX - address)
        throw std::invalid_argument("invalid_mapping");
    auto next = regions.upper_bound(address);
    if (next != regions.end() && next->second.start < address + size)
        throw std::runtime_error("overlapping_guest_mapping");
    if (size > mapping_budget - live_bytes) throw std::runtime_error("fex_mapping_limit");
    auto& region = regions.try_emplace(next, address + size, address, size, elf, arena)->second;
    if (rights) {
        rights->update(address, size, &region);
        if (elf == 4 && size == page && address < Rights::extent && address % Rights::granule &&
            rights->candidate == Rights::extent) {
            rights->candidate = address;
            refresh_segment();
        }
    }
    live_bytes += size;
#ifdef PS5_ARM_MEMORY_STATS
    ++arena_activity.maps;
    if (region.owner->reservation) {
        ++arena_activity.admitted;
        arena_activity.admitted_bytes += size;
    } else if (arena && arena->eligible(address, size, elf)) {
        ++arena_activity.failures;
    }
#endif
    if (elf & 1) bump_text_epoch(cold::Mutation::map, address, size);
    return region.bytes;
}

bool FexMemory::overlaps_gpu_alias(uint64_t address, uint64_t size) const {
    if (!alias_groups || !size) return false;
    if (size > UINT64_MAX - address) return true;
    for (auto it = regions.upper_bound(address); it != regions.end() && it->second.start < address+size; ++it)
        if (it->second.owner->alias_views) return true;
    return false;
}

bool FexMemory::map_gpu_alias(uint64_t address, uint64_t source, uint64_t size) {
    constexpr auto limit = 1ull << 47;
    if (!address || !source || !size || (address | source | size) % 16384 || has_gpu_fences() ||
        size > limit || std::max(address,source) > limit-size) return false;
    const auto it = regions.find(source+size);
    if (it == regions.end() || it->second.start != source) return false;
    const auto& r = it->second;
    if (!r.uniform || r.permissions.front() != gpu_only || r.owner->generation ||
        r.owner->reservation || r.owner->flags.size() != size/page) return false;
    const auto next = regions.upper_bound(address);
    if (next != regions.end() && next->second.start < address+size) return false;

    // Whole aliases share the original bytes and immutable GPU-only flags.
    // No CPU translation or arena permission is installed at the new VA.
    regions.try_emplace(next,address+size,address,r);
    auto& views = r.owner->alias_views;
    if (!views) {
        ++alias_groups;
        views = 1;
    }
    ++views;
    return true;
}

bool FexMemory::unmap_gpu_aliases(std::span<const uint64_t> addresses, uint64_t size,
                                  const std::function<void()>& detach) {
    if (!alias_groups || addresses.size() < 2 || addresses.size() > regions.size() ||
        !size || has_gpu_fences()) return false;
    std::vector<uint64_t> sorted(addresses.begin(),addresses.end());
    std::ranges::sort(sorted);
    const Allocation* owner{};
    uint64_t previous{};
    for (auto at : sorted) {
        if (at == previous || size > UINT64_MAX-at) return false;
        const auto it = regions.find(at+size);
        if (it == regions.end() || it->second.start != at) return false;
        const auto* current = it->second.owner.get();
        if (current->alias_views != sorted.size() || (owner && current != owner)) return false;
        previous = at;
        owner = current;
    }

    // Remove every borrowed pointer before freeing the allocation once.
    detach();
    tlb.fill({});
    cache.fill(nullptr);
    for (auto at : sorted) {
        bump_text_epoch(cold::Mutation::unmap,at,size);
        regions.erase(at+size);
    }
    data_epoch = code_epoch;
    live_bytes -= size;
    --alias_groups;
    return true;
}

void FexMemory::discard_unpublished(uint64_t address, uint64_t size) {
    auto it = regions.find(address + size);
    if (it == regions.end() || it->second.start != address || it->second.owner->alias_views)
        throw std::logic_error("invalid_mapping_rollback");
#ifdef PS5_ARM_MEMORY_STATS
    Invalidation timer{invalidation_ns};
#endif
    tlb.fill({});
    cache.fill(nullptr);
    bump_text_epoch(cold::Mutation::rollback, address, size);
    data_epoch = code_epoch;
    if (rights) {
        rights->update(address, size, nullptr);
        if (rights->overlaps(address, size)) {
            rights->segment = {};
            rights->candidate = Rights::extent;
        }
    }
    live_bytes -= size;
    regions.erase(it);
#ifdef PS5_ARM_MEMORY_STATS
    ++arena_activity.rollbacks;
#endif
}

void FexMemory::unmap(uint64_t address, uint64_t size, const std::function<void()>& detach, bool module) {
    if (!size || (address | size) % page || size > UINT64_MAX - address || has_gpu_fences())
        throw std::invalid_argument(module ? "invalid_module_unmap" : "invalid_data_unmap");
    const auto end = address + size;
    const auto first = regions.upper_bound(address);
    auto last = first;
    if (module) {
        // A loader segment is one complete, unchanged allocation.
        if (first == regions.end() || first->first != end || first->second.start != address ||
            first->second.owner->flags.size() != size / page || !first->second.uniform)
            throw std::invalid_argument("invalid_module_unmap");
        const auto flags = first->second.permissions.front();
        if (flags != 1 && flags != 4 && flags != 5 && flags != 6)
            throw std::invalid_argument("invalid_module_unmap");
        ++last;
    } else {
        // One protected range in CheckedMemory can span several allocations.
        for (auto pos = address; pos < end; ++last) {
            if (last == regions.end() || last->second.start > pos || last->second.owner->alias_views)
                throw std::invalid_argument("invalid_data_unmap");
            const auto& r = last->second;
            const auto stop = std::min(end, last->first);
            const auto slice = r.permissions.subspan((pos - r.start) / page, (stop - pos) / page);
            if (!std::ranges::all_of(slice, [](uint8_t f) { return f == 4 || f == 6 || f == gpu_only; }))
                throw std::invalid_argument("invalid_data_unmap");
            pos = stop;
        }
    }
    decltype(regions) fragments;
    if (first->second.start < address)
        fragments.try_emplace(address, first->second, first->second.start, address);
    const auto tail = std::prev(last);
    if (end < tail->first)
        fragments.try_emplace(tail->first, tail->second, end, tail->first);
    if (rights && rights->overlaps(address, size)) {
        rights->segment = {};
        try {
            detach();
        } catch (...) {
            refresh_segment();
            throw;
        }
        rights->candidate = Rights::extent;
    } else {
        detach();
    }

    // No allocations or fallible state changes after successful detachment.
#ifdef PS5_ARM_MEMORY_STATS
    Invalidation timer{invalidation_ns};
#endif
    tlb.fill({});
    cache.fill(nullptr);
    bump_text_epoch(cold::Mutation::unmap, address, size);
    data_epoch = code_epoch;
    if (rights) rights->update(address, size, nullptr);
    for (auto it = first; it != last; ++it) {
        auto& r = it->second;
        // Registered storage may remain pinned after the last guest detach.
        if (r.owner.use_count() == 1 || r.owner->generation) continue;
        // Keep the virtual reservation for surviving slices. Discard only
        // whole host pages inside the hole. This is a residency hint, never
        // a substitute for a new zero-filled mapping on guest address reuse.
        const auto mask = uintptr_t(getpagesize()) - 1;
        const auto base = reinterpret_cast<uintptr_t>(r.bytes);
        const auto lo = (base + (std::max(address, r.start) - r.start) + mask) & ~mask;
        const auto hi = (base + (std::min(end, it->first) - r.start)) & ~mask;
        if (lo < hi) madvise(reinterpret_cast<void*>(lo), hi - lo, MADV_FREE_REUSABLE);
    }
    regions.erase(first, last);
    regions.merge(fragments);
#ifdef PS5_ARM_MEMORY_STATS
    ++arena_activity.unmaps;
#endif
    live_bytes -= size;
}

void FexMemory::protect(uint64_t address, uint64_t size, unsigned elf) {
#ifdef PS5_ARM_MEMORY_STATS
    Invalidation timer{invalidation_ns};
#endif
    if (!size || (address | size) % page || size > UINT64_MAX - address || (elf != 4 && elf != 6 && elf != gpu_only))
        throw std::invalid_argument("invalid_data_protection");
    const auto end = address + size;
    const auto first = regions.upper_bound(address);
    // Validate before changing any fragment. No allocations on commit.
    for (bool commit : {false, true}) {
        // No negative translations are cached. Mapping disjoint new
        // storage needs no invalidation, but permissions are in the tag.
        if (commit) {
#ifdef PS5_ARM_MEMORY_STATS
            ++arena_activity.protects;
#endif
            tlb.fill({});
            bump_text_epoch(cold::Mutation::protect, address, size);
            data_epoch = code_epoch;
        }
        auto pos = address;
        for (auto it = first; pos < end; ++it) {
            if (it == regions.end() || it->second.start > pos || it->second.owner->alias_views)
                throw std::invalid_argument("invalid_data_range");
            auto& region = it->second;
            auto next = std::min(end, it->first);
            const auto lo = region.permissions.begin() + (pos - region.start) / page;
            const auto hi = region.permissions.begin() + (next - region.start) / page;
            if (commit) {
                if (region.owner->generation) region.owner->generation = data_epoch;
                region.uniform = (lo == region.permissions.begin() && hi == region.permissions.end()) ||
                                 (region.uniform && region.permissions.front() == elf);
                const bool segment = rights && rights->overlaps(pos, next - pos);
                if (segment) rights->segment = {};
                std::fill(lo, hi, static_cast<uint8_t>(elf));
                if (rights) rights->update(pos, next - pos, &region);
                if (segment) refresh_segment();
            } else if (!std::all_of(lo, hi, [](auto f) { return f == 4 || f == 6 || f == gpu_only; }))
                throw std::invalid_argument("invalid_data_range");
            pos = next;
        }
    }
}

bool FexMemory::covers_page(std::span<const GpuWriteRange> ranges, uint64_t address) {
    const auto base = address - address % page;
    const auto it = std::partition_point(ranges.begin(), ranges.end(), [base](const auto& range) {
        return range.address + range.size <= base;
    });
    return it != ranges.end() && it->address <= (base | (page - 1));
}

bool FexMemory::gpu_page(uint64_t address) const {
    return covers_page(gpu_ranges, address);
}

void FexMemory::watch_gpu_reads(std::span<const GpuWriteRange> sorted_union) {
    if (sorted_union.empty() && watched_reads.empty()) return;
#ifdef PS5_ARM_MEMORY_STATS
    Invalidation timer{invalidation_ns};
#endif
    uint64_t end = 0;
    for (const auto& r : sorted_union) {
        if (!r.size || r.address < end || r.size > UINT64_MAX - r.address)
            throw std::invalid_argument("invalid_gpu_read_watch");
        end = r.address + r.size;
    }
    replace_ranges(watched_reads, sorted_union, Rights::watch);
#ifdef PS5_ARM_MEMORY_STATS
    ++arena_activity.watches;
    arena_activity.read_ranges += watched_reads.size();
#endif
    for (auto& entry : tlb)
        if (entry.tag && watched_page(entry.tag)) entry = {};
}

void FexMemory::fence_gpu_pages(std::span<const GpuWriteRange> ranges) {
#ifdef PS5_ARM_MEMORY_STATS
    Invalidation timer{invalidation_ns};
#endif
    // defer_gpu_writes has validated RW data and coalesced these intervals.
    // A single cached tag grants access to the entire guest page. Evict
    // even partial overlaps, including an outstanding virtual ticket.
    replace_ranges(gpu_ranges, ranges, Rights::fence);
#ifdef PS5_ARM_MEMORY_STATS
    ++arena_activity.fences;
    arena_activity.write_ranges += gpu_ranges.size();
#endif
    for (auto& entry : tlb)
        if (entry.tag && gpu_page(entry.tag)) entry = {};
}

void FexMemory::release_gpu_pages() {
    if (gpu_ranges.empty()) return;
#ifdef PS5_ARM_MEMORY_STATS
    Invalidation timer{invalidation_ns};
    ++arena_activity.releases;
#endif
    replace_ranges(gpu_ranges, {}, Rights::fence);
}

template<bool Host>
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
        const auto at = region->start + i * page;
        if ((!gpu_ranges.empty() && gpu_page(at)) || (!Host && watched_page(at))) return nullptr;
        const auto flags = region->permissions[i];
        if ((flags & required) != required || (flags & forbidden)) return nullptr;
    }
    if constexpr (Host) return region->bytes + offset;
    const auto base = address - address % page;
    tlb[address / page % tlb.size()] = {
        base | region->permissions[offset / page], region->bytes + (base - region->start)};
    return region->bytes + offset;
}

template uint8_t* FexMemory::fill<false>(uint64_t, uint64_t, unsigned, unsigned) const;
template uint8_t* FexMemory::fill<true>(uint64_t, uint64_t, unsigned, unsigned) const;
}
