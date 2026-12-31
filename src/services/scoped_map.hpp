#pragma once

#include "ps5/cpu.hpp"
#include "services/allocation_trace.hpp"
#include "services/scoped_direct.hpp"
#include "services/scoped_vm.hpp"
#include "services/session_mapping.hpp"

#include <algorithm>
#include <bit>
#if PS5_TRACE_SCOPED_MAP
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#endif
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace ps5::services {
inline constexpr std::string_view scoped_map_nid = "L-Q3LEjIbgA";

// One paused engine per session. Callers retain ownership of reservations
// and physical allocations. Mapped releases must go through release_direct.
// Only complete, unpinned device-only views can share one allocation.
// No virtual replacement or executable pages.
class ScopedMap : public SessionMapping<ScopedMap> {
    friend struct ReservedMemory;
    friend class ScopedPrt;
    friend struct ScopedFusionStorage;
    // Session-owned direct pages referenced by registered fused programs.
    static constexpr uint32_t shader_flag = 0x40000000u;
    std::vector<cpu::PrtRange> sparse;
    static constexpr uint64_t page = 0x4000, limit = 1ull << 47;
    static constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, exhausted = 0x8002000c;
    struct Mapping {
        uint64_t address, physical, size;
        uint32_t protection, flags;
        // Retyping is restricted to unshared pages.
        uint32_t type_override = UINT32_MAX;
        // Copies retain identity. Splits, replacements and restores get fresh identities.
        // Never let an archive supply a host ownership identity.
        uint64_t identity = next_mapping_generation();
        bool alias_group{};
        bool ordinary() const {
            return (flags == 0x10 || flags == 0x400010) && type_override == UINT32_MAX;
        }
        void checkpoint(auto& ar) { ar(address, physical, size, protection, flags, type_override); }
    };
    std::vector<Mapping> mappings;
    uint64_t used{};
    // Bound the extra virtual views separately. Only the original consumes backing.
    uint64_t alias_bytes{};
    // Charge each fresh physical run once. Sparse views and reuse add no backing.
    uint64_t backing_budget = budget;
    bool large_profile{};

    uint64_t remaining_backing() const {
        return backing_budget - std::min(used, backing_budget);
    }
#if PS5_TRACE_SCOPED_MAP
    unsigned traced_failures{};
#endif
    uint64_t revision = next_mapping_generation();
    void changed() { revision = next_mapping_generation(); }

    static bool overlaps(uint64_t a, uint64_t n, uint64_t b, uint64_t m) {
        return n && m && (a <= b ? b - a < n : a - b < m);
    }

public:
    // Internal view marker. Guest map flags cannot select this owner.
    static constexpr uint32_t prt_flag = 0x80000000u;
    std::span<const cpu::PrtRange> sparse_ranges() const { return sparse; }
    static constexpr uint64_t budget = 1536ull << 20;
    static constexpr uint64_t extended_budget = 3ull << 30;
    // Session-local virtual backing limit. Both macOS CPU backends map
    // anonymous pages on demand. This does not increase the physical pool,
    // the checked copy/fill limits or either checkpoint profile.
    static constexpr uint64_t large_budget = 8ull << 30;
    static_assert(large_budget <= ScopedDirect::capacity);
    static ScopedMap large() {
        auto result = automatic();
        result.large_profile = true;
        return result;
    }

    static ScopedMap automatic() {
        ScopedMap result;
        result.backing_budget = large_budget;
        return result;
    }

    ScopedMap() = default;
    explicit ScopedMap(bool extended) : backing_budget(extended ? extended_budget : budget) {}

    // AnyPS5 7251c7a8 DirectMemory/Export.cpp:673-678. A zero length
    // succeeds even for invalid arguments. Type 10 is reserved.
    static std::optional<uint32_t> mtype_error(uint64_t length, uint32_t type, uint32_t prot) {
        if (!length) return 0;
        if (type == 10) return 0x8002000du;
        if (type > INT32_MAX || type == 127 || (prot & ~0x3f7u)) return invalid;
        return std::nullopt;
    }

    static bool shared_protection(uint32_t prot) {
        return prot == 0x11 || prot == 0x12 || prot == 0x13 || prot == 0x32 || prot == 0x33;
    }

    // Keep the vector wire format (count, records, used) while checking the
    // host-selected limit before allocating any records on restore.
    template<class A> void checkpoint(A& ar) {
        if (backing_budget == large_budget) throw std::runtime_error("checkpoint_large_mappings");
        checkpoint_records(ar);
    }

private:
    template<class A> void checkpoint_records(A& ar) {
        uint64_t count = mappings.size(), total = 0, recorded = used;
        ar(count);
        if (count > backing_budget / page) throw std::runtime_error("checkpoint_map_limit");
        std::vector<Mapping> staged;
        if (ar.loading()) staged.resize(count);
        for (auto& m : ar.loading() ? staged : mappings) {
            ar(m);
            if (!m.size || m.size % page || m.size > backing_budget - total)
                throw std::runtime_error("checkpoint_map_limit");
            if (m.type_override != UINT32_MAX &&
                (mtype_error(m.size, m.type_override, m.protection) ||
                 (m.flags == prt_flag ? (m.protection & ~0xc1u) != 0x32 : !shared_protection(m.protection))))
                throw std::runtime_error("checkpoint_map_type");
            total += m.size;
        }
        ar(recorded);
        if (recorded != total) throw std::runtime_error("checkpoint_map_accounting");
        if (ar.loading()) {
            mappings.swap(staged);
            used = recorded;
            changed();
        }
    }

public:
    static constexpr uint64_t fill_limit = 128ull << 20;
    uint64_t generation() const { return revision; }
    uint64_t mapped_bytes() const { return used; }
    bool has_gpu_aliases() const { return alias_bytes != 0; }
    bool gpu_alias_overlaps(uint64_t address, uint64_t bytes) const {
        return has_gpu_aliases() && std::ranges::any_of(mappings, [&](const auto& m) {
            return m.alias_group && overlaps(address, bytes, m.address, m.size);
        });
    }
    std::span<const Mapping> query_mappings() const { return mappings; }

    // Equal addresses and physical offsets can refer to recycled pages.
    // Some submit descriptors and registered programs live outside direct memory.
    bool same_owner(const ScopedMap& prior, uint64_t address, uint64_t bytes) const {
        auto owner = [&](const ScopedMap& table) -> uint64_t {
            for (const auto& m : table.mappings)
                if (DirectView{m.address,m.size,m.protection}.contains(address,bytes)) return m.identity;
            return 0;
        };
        const auto id = owner(*this);
        if (id) return id == owner(prior);
        return !overlaps_virtual(address,bytes) && !prior.overlaps_virtual(address,bytes);
    }

    // One heap slab can span multiple adjacent physical allocations.
    // map() forbids virtual overlap, so disjoint intersections must sum
    // to the entire request. The live caller separately verifies that
    // each operand stays inside one reservation.
    bool covers_virtual(uint64_t start, uint64_t size) const {
        if (!size || size > limit || start > limit - size) return false;
        uint64_t covered = 0;
        for (const auto& m : mappings) {
            const auto lo = std::max(start, m.address);
            const auto hi = std::min(start + size, m.address + m.size);
            if (lo < hi) covered += hi - lo;
        }
        return covered == size;
    }

    // Reasserting existing data permissions must not split or replace a
    // live view. Check every page and its backing, including both edges.
    bool unchanged_protection(const ScopedDirect& direct, uint64_t address, uint64_t length,
                              uint64_t protection) const {
        if (!address || !length || address >= limit || length > limit - address || (protection & 4))
            return false;
        const auto first = address & ~(page - 1);
        const auto end = (address + length + page - 1) & ~(page - 1);
        if (!covers_virtual(first, end - first)) return false;
        for (const auto& m : mappings) {
            if (!overlaps(first, end - first, m.address, m.size)) continue;
            if (!m.ordinary() || m.protection != protection || !direct.contains(m.physical, m.size))
                return false;
        }
        return true;
    }

    // DirectMemory.cpp:1916-1925,2030-2049. Round outwards to 16 KiB.
    // Validate every physical owner and stage both possible edge splits
    // before asking the engine to change guest data permissions once.
    uint32_t mtypeprotect(cpu::Engine& engine, const ScopedDirect& direct, uint64_t address,
                          uint64_t length, uint32_t type, uint32_t protection) {
        if (const auto result = mtype_error(length, type, protection)) return *result;
        if (!shared_protection(protection) || !address || address >= limit || length > limit - address)
            return invalid;
        const auto first = address & ~(page - 1);
        const auto end = (address + length + page - 1) & ~(page - 1);
        if (!covers_virtual(first, end - first)) return exhausted;
        std::vector<Mapping> next;
        try {
            next.reserve(mappings.size() + 2);
        } catch (const std::bad_alloc&) {
            return exhausted;
        }
        for (const auto& m : mappings) {
            const auto lo = std::max(first, m.address);
            const auto hi = std::min(end, m.address + m.size);
            if (lo >= hi) {
                next.push_back(m);
                continue;
            }
            if (m.alias_group || m.flags == shader_flag || !direct.contains(m.physical, m.size)) return exhausted;
            if (lo > m.address)
                next.push_back({m.address, m.physical, lo - m.address, m.protection, m.flags, m.type_override});
            next.push_back({lo, m.physical + (lo - m.address), hi - lo, protection, m.flags, type});
            if (hi < m.address + m.size)
                next.push_back({hi, m.physical + (hi - m.address), m.address + m.size - hi,
                                m.protection, m.flags, m.type_override});
        }
        DirectView{first, end - first, protection}.protect_shared(engine);
        mappings.swap(next);
        changed();
        return 0;
    }

    uint64_t fill(cpu::GuestMemory& memory, uint64_t start, uint64_t value, uint64_t size) const {
        if (size > fill_limit || !covers_virtual(start, size))
            throw std::runtime_error("unowned_direct_fill");
        if (large_profile) {
            if (memory.fill(start, static_cast<uint8_t>(value), size) != cpu::CopyResult::ok)
                throw std::runtime_error("memset_write_denied");
            return start;
        }
        const std::vector<uint8_t> data(size, static_cast<uint8_t>(value));
        if (memory.write(start, data) != cpu::CopyResult::ok)
            throw std::runtime_error("memset_write_denied");
        return start;
    }

    // Scoped libc memcpy across fully covered virtual ranges. Snapshot
    // the entire source before the one permission-checked destination write.
    uint64_t copy(cpu::GuestMemory& memory, uint64_t dst, uint64_t src, uint64_t size) const {
        if (size > fill_limit || !covers_virtual(dst, size) || !covers_virtual(src, size))
            throw std::runtime_error("unowned_direct_copy");
        if (overlaps(dst, size, src, size)) throw std::runtime_error("overlapping_direct_copy");
        std::vector<uint8_t> snapshot(size);
        if (memory.read(src, snapshot) != cpu::CopyResult::ok)
            throw std::runtime_error("memcpy_read_denied");
        if (memory.write(dst, snapshot) != cpu::CopyResult::ok)
            throw std::runtime_error("memcpy_write_denied");
        return dst;
    }

    bool overlaps_physical(uint64_t start, uint64_t size) const {
        return std::ranges::any_of(mappings, [&](auto m) { return overlaps(start, size, m.physical, m.size); });
    }

    // AnyPS5 7251c7a8 DirectMemory/Export.cpp:195,525 and
    // DirectMemory.cpp:2390. Release all intersecting views before recycling
    // physical pages. The engine can retire one mapping per transaction.
    struct Pin { uint64_t address, size; };
    uint32_t release_direct(cpu::Engine& engine, ScopedDirect& direct, uint64_t start, uint64_t length,
                            std::span<const Pin> pins = {}) {
        constexpr uint32_t busy = 0x80020010;
        if (!ScopedDirect::valid_span(start, length)) return invalid;
        if (!overlaps_physical(start, length)) return direct.release(start, length);
        if (!direct.contains(start, length)) return busy;
        const auto end = start + length;
        uint64_t first = 0, removed = 0;
        std::vector<uint64_t> group;
        std::vector<Mapping> next;
        try {
            // A cut can split at most one disjoint physical mapping.
            next.reserve(mappings.size() + 1);
        } catch (const std::bad_alloc&) {
            return exhausted;
        }
        for (const auto& m : mappings) {
            const auto lo = std::max(start, m.physical);
            const auto hi = std::min(end, m.physical + m.size);
            if (lo >= hi) {
                next.push_back(m);
                continue;
            }
            // AnyPS5 7251c7a8 DirectMemory.cpp:2390. Release every view of
            // this backing together. Partial group splits remain unsupported.
            if (m.alias_group) {
                if (start != m.physical || length != m.size) return busy;
                for (const auto& pin : pins)
                    if (overlaps(m.address, length, pin.address, pin.size)) return busy;
                try { group.push_back(m.address); }
                catch (const std::bad_alloc&) { return exhausted; }
                removed = length;
                continue;
            }
            if (removed || m.flags == shader_flag || !direct.contains(m.physical, m.size)) return busy;
            const auto left = lo - m.physical, right = hi - m.physical;
            first = m.address + left;
            removed = right - left;
            for (const auto& pin : pins)
                if (overlaps(first, removed, pin.address, pin.size)) return busy;
            if (left) next.push_back({m.address, m.physical, left, m.protection, m.flags, m.type_override});
            if (right < m.size)
                next.push_back({m.address + right, hi, m.size - right, m.protection, m.flags, m.type_override});
        }
        if (!removed || removed > used) return busy;
        return direct.release_mapped(start, length, [&] {
            if (group.empty()) engine.unmap_data(first, removed);
            else {
                if (!engine.unmap_gpu_aliases(group, length)) return false;
                alias_bytes -= (group.size() - 1) * length;
            }
            mappings.swap(next);
            used -= removed;
            changed();
            AllocationTrace::event("unmap", removed);
            return true;
        });
    }
    // A submitted command extent must belong to one mapping. Engine
    // permissions are independent and must be checked at the time of use.
    std::optional<DirectView> direct_view(uint64_t address, uint64_t size) const {
        for (const auto& m : mappings) {
            DirectView view{m.address, m.size, m.protection, m.ordinary()};
            if (view.contains(address, size)) return view;
        }
        return std::nullopt;
    }

    bool overlaps_virtual(uint64_t start, uint64_t size) const {
        for (auto r : sparse) if (overlaps(start, size, r.address, r.size)) return true;
        return std::ranges::any_of(mappings, [&](auto m) { return overlaps(start, size, m.address, m.size); });
    }

    // AnyPS5 7251c7a8 core/libs/prx/libkernel/DirectMemory/Export.cpp:416
    // sceKernelMapDirectMemory(void**, size_t, int, int, int64_t, size_t).
    // DirectMemory.cpp:290-295,359-386,1437-1441,1554-1584. Bit 1 implies
    // CPU read/write. 0xc2 has neither CPU execute (4) nor GPU bits (0x30).
    uint32_t map(cpu::Engine& engine, const cpu::Registers& r,
                 auto&& reservation_contains, auto&& physical_contains, std::span<const Pin> pins = {}) {
        static_assert(std::endian::native == std::endian::little);
        const auto slot = r.rdi, length = r.rsi, physical = r.r8, alignment = r.r9 ? r.r9 : page;
        const auto prot = uint32_t(r.rdx), flags = uint32_t(r.rcx);
        constexpr uint32_t fixed = 0x10, no_coalesce = 0x400000;
        // A GPU-only mapping grants no guest CPU access. Keep that separate
        // from shared data, even though both need writable device backing.
        const bool gpu_only = prot == 0x30;
        const bool shared = (prot & ~0xc1u) == 0x32;
#if PS5_TRACE_SCOPED_MAP
        // Never dereference an output slot for diagnostics. A zero address
        // means the fixed target was unavailable or not yet checked.
        const auto reject = [&](uint32_t code, const char* reason, uint64_t address = 0) {
            const auto* option = std::getenv("PS5_TRACE_SCOPED_MAP");
            if (option && std::string_view(option) == "1" && traced_failures < 16) {
                ++traced_failures;
                std::fprintf(stderr,
                    "SCOPED_MAP_FAILURE reason=%s result=%08x slot=%" PRIx64 " address=%" PRIx64
                    " physical=%" PRIx64 " size=%" PRIu64 " alignment=%" PRIu64
                    " prot=%x flags=%x used=%" PRIu64 " budget=%" PRIu64 "\n",
                    reason, code, slot, address, physical, length, alignment, prot, flags, used, backing_budget);
                if (std::string_view(reason) == "physical_overlap") {
                    for (const auto& m : mappings) {
                        if (!overlaps(physical, length, m.physical, m.size)) continue;
                        const auto start = std::max(physical, m.physical);
                        const auto end = std::min(physical + length, m.physical + m.size);
                        std::fprintf(stderr,
                            "SCOPED_MAP_CONFLICT address=%" PRIx64 " physical=%" PRIx64
                            " size=%" PRIu64 " intersection_start=%" PRIx64 " intersection_size=%" PRIu64 "\n",
                            m.address, m.physical, m.size, start, end - start);
                    }
                }
            }
            return code;
        };
#define PS5_MAP_REJECT(code, reason, ...) \
        (AllocationTrace::event("map_" reason), reject(code, reason __VA_OPT__(,) __VA_ARGS__))
#else
#define PS5_MAP_REJECT(code, reason, ...) (AllocationTrace::event("map_" reason), (code))
#endif
        if ((flags != fixed && flags != (fixed | no_coalesce)) ||
            (prot != 1 && prot != 2 && prot != 3 && prot != 0xc2 && !shared && !gpu_only) ||
            !length || length % page || physical % page || physical > INT64_MAX ||
            length > uint64_t(INT64_MAX) - physical || alignment < page || !std::has_single_bit(alignment))
            return PS5_MAP_REJECT(invalid, "arguments");
        const bool can_share = gpu_only && backing_budget == large_budget && !large_profile;
        if (length > remaining_backing() && !can_share) return PS5_MAP_REJECT(exhausted, "budget");
        std::array<uint8_t, 8> bytes{};
        auto& memory = engine.memory();
        if (!slot || slot > limit - bytes.size() || memory.read(slot, bytes) != cpu::CopyResult::ok)
            return PS5_MAP_REJECT(fault, "slot_read");
        const auto address = std::bit_cast<uint64_t>(bytes);
        if (!address || address % alignment || address >= limit || length > limit - address)
            return PS5_MAP_REJECT(invalid, "address", address);
        if (overlaps(slot, bytes.size(), address, length)) return PS5_MAP_REJECT(fault, "slot_overlap", address);
        if (!reservation_contains(address, length)) return PS5_MAP_REJECT(exhausted, "reservation", address);
        if (!physical_contains(physical, length)) return PS5_MAP_REJECT(exhausted, "allocation", address);
        if (overlaps_virtual(address, length)) return PS5_MAP_REJECT(exhausted, "virtual_overlap", address);
        // AnyPS5 7251c7a8 DirectMemory.cpp:1093-1144,1577. Reuse the
        // same storage only for identical whole device views. A second
        // zeroed allocation would not preserve guest writes.
        size_t owner = mappings.size();
        for (size_t i = 0; i < mappings.size(); ++i) {
            const auto& m = mappings[i];
            if (!overlaps(physical, length, m.physical, m.size)) continue;
            if (!can_share || !m.ordinary() || m.protection != prot ||
                m.physical != physical || m.size != length)
                return PS5_MAP_REJECT(exhausted, "physical_overlap", address);
            for (const auto& pin : pins)
                if (overlaps(m.address, m.size, pin.address, pin.size))
                    return PS5_MAP_REJECT(exhausted, "physical_overlap", address);
            if (owner == mappings.size()) owner = i;
        }
        const bool alias = owner != mappings.size();
        if (length > (alias ? backing_budget - alias_bytes : remaining_backing()))
            return PS5_MAP_REJECT(exhausted, "budget");

        // The fixed result is the input pointer. Validate the complete output
        // with an identical write before map(), which has no rollback API.
        if (memory.write(slot, bytes) != cpu::CopyResult::ok) return PS5_MAP_REJECT(fault, "slot_write", address);
        // A split or checkpoint restore may have reduced spare capacity.
        if (mappings.size() == mappings.capacity()) {
            try {
                const auto max_records = (backing_budget + alias_bytes + (alias ? length : 0)) / page;
                mappings.reserve(std::min<size_t>(max_records, 2 * mappings.size() + 1));
            } catch (const std::bad_alloc&) {
                return PS5_MAP_REJECT(exhausted, "metadata", address);
            }
        }
        // All fallible metadata work precedes engine publication. Invalidate
        // snapshots taken before the existing view became shared.
        if (alias) {
            if (!engine.map_gpu_alias(address, mappings[owner].address, length))
                return PS5_MAP_REJECT(exhausted, "physical_overlap", address);
            for (auto& m : mappings) {
                if (m.physical != physical) continue;
                m.alias_group = true;
                m.identity = next_mapping_generation();
            }
            alias_bytes += length;
        } else {
            DirectView{address, length, prot}.install(engine);
            used += length;
        }
#undef PS5_MAP_REJECT
        mappings.push_back({address, physical, length, prot, flags});
        mappings.back().alias_group = alias;
        changed();
        AllocationTrace::event("map", length);
        return 0;
    }
};

// One reservation table, physical pool and live view table per paused
// session. AMM owns a separate window inside the guest reservation arena.
struct ReservedMemory {
    ScopedVm vm;
    ScopedDirect direct;
    ScopedMap mappings;

    ReservedMemory(bool large, bool extended, bool automatic_direct = false)
        : direct(large ? ScopedDirect::large() : ScopedDirect{}),
          mappings(large ? ScopedMap::large() : automatic_direct ? ScopedMap::automatic() : ScopedMap(extended)) {}

    // Native automatic wire only. The caller has already checked the session
    // identity and visits vm separately. Neither limit is read from the file.
    template<class A> void checkpoint_automatic(A& ar) {
        if (mappings.has_gpu_aliases()) throw std::runtime_error("checkpoint_gpu_aliases");
        if (mappings.large_profile || mappings.backing_budget != ScopedMap::large_budget ||
            direct.block_limit != ScopedDirect::capacity / ScopedDirect::page)
            throw std::runtime_error("checkpoint_memory_profile");
        vm.validate_checkpoint();
        if (direct.installing) throw std::runtime_error("checkpoint_direct_install");

        auto transfer = [&](ScopedDirect& pool, ScopedMap& views) {
            auto records = [&](auto& entries) {
                uint64_t count = entries.size();
                ar(count);
                if (count > pool.block_limit) throw std::runtime_error("checkpoint_direct_limit");
                if (ar.loading()) entries.resize(count);
                for (auto& entry : entries) ar(entry);
            };
            records(pool.blocks);
            uint64_t end{};
            for (const auto& b : pool.blocks) {
                if (b.start < end || b.end <= b.start || (b.pooled && b.type) ||
                    !ScopedDirect::valid_span(b.start, b.end - b.start))
                    throw std::runtime_error("checkpoint_direct_range");
                end = b.end;
            }
            records(pool.mapped);
            views.checkpoint_records(ar);

            // Pins are independent of virtual views. Check physical ownership
            // and uniqueness without reordering the live mapping tables.
            using Range = std::pair<uint64_t, uint64_t>;
            std::vector<Range> physical, addresses;
            for (const auto& pin : pool.mapped) {
                if (pin.end <= pin.start || !pool.contains(pin.start, pin.end - pin.start))
                    throw std::runtime_error("checkpoint_direct_pin");
                physical.emplace_back(pin.start, pin.end);
            }
            for (const auto& m : views.mappings) {
                if (!m.address || m.address % ScopedMap::page || m.address >= ScopedMap::limit ||
                    m.size > ScopedMap::limit - m.address ||
                    !(m.flags == ScopedMap::prt_flag ? pool.amm_contains(m.physical, m.size)
                                                    : pool.contains(m.physical, m.size)))
                    throw std::runtime_error("checkpoint_map_owner");
                if (m.flags != ScopedMap::prt_flag && m.flags != ScopedMap::shader_flag) {
                    const auto p = m.protection;
                    if ((m.flags != 0x10 && m.flags != 0x400010) ||
                        (p != 1 && p != 2 && p != 3 && p != 0xc2 && p != 0x30 &&
                         (p & ~0xc1u) != 0x32 && !ScopedMap::shared_protection(p)) ||
                        !vm.contains(m.address, m.size))
                        throw std::runtime_error("checkpoint_direct_view");
                }
                physical.emplace_back(m.physical, m.physical + m.size);
                addresses.emplace_back(m.address, m.address + m.size);
            }
            auto disjoint = [](auto& ranges) {
                std::ranges::sort(ranges);
                for (size_t i = 1; i < ranges.size(); ++i)
                    if (ranges[i].first < ranges[i - 1].second)
                        throw std::runtime_error("checkpoint_map_overlap");
            };
            disjoint(physical);
            disjoint(addresses);
        };
        if (!ar.loading()) return transfer(direct, mappings);
        auto pool = ScopedDirect::large();
        auto views = ScopedMap::automatic();
        transfer(pool, views);
        pool.extend_prefix();
        direct = std::move(pool);
        mappings = std::move(views);
    }

    uint32_t map(cpu::Engine& engine, const cpu::Registers& args, const auto& amm,
                 std::span<const ScopedMap::Pin> pins = {}) {
        return mappings.map(engine, args,
            [&](auto at, auto n) { return !amm.overlaps_amm(at, n) && vm.contains(at, n); },
            [&](auto offset, auto n) {
                return direct.contains(offset, n) && !direct.overlaps_mapping(offset, offset + n);
            }, pins);
    }

    uint32_t unreserve(uint64_t at, uint64_t size, const auto& amm) {
        if (amm.overlaps_amm(at, size) || mappings.overlaps_virtual(at, size)) return 0x80020010u;
        return vm.munmap(at, size);
    }
};
}
