#pragma once

#include "services/scoped_map.hpp"
#include "services/scoped_vm.hpp"
#include "cpu/prt_detach.hpp"
#include "cpu/zero_snapshot.hpp"
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <map>
#include <memory>

namespace ps5::services {
// AnyPS5 7251c7a8 libkernel/Apr/src/Apr.cpp:666-734 and Apr/include/AmmPool.hpp.
// Plan a submission against a private copy. Unbacked spans are GPU zero
// views, never CPU mappings. Only new physical runs consume the byte budget.
class ScopedPrt {
    static constexpr uint64_t page = ScopedDirect::page;
    static constexpr uint32_t invalid = 0x80020016, busy = 0x80020010, exhausted = 0x8002000c;
    static constexpr size_t range_limit = 65536;
    ScopedMap staged;
    // Surviving live runs precede this submission's new allocations.
    size_t original;
    // A null chunk represents a checked all-zero snapshot. Always restore
    // those bytes explicitly too, without relying on fresh mapping contents.
    struct Removal {
        uint64_t address, size;
        std::vector<std::unique_ptr<uint8_t[]>> prior;
    };
    std::vector<Removal> removed;
    uint64_t undo_bytes{};
    std::map<uint64_t, uint64_t> free; // Physical start -> exclusive end.

    // One diagnostic per cause per process, including ordinary Release builds.
    enum class Cause { undo, records, backing, amm_pages };
    uint32_t reject(Cause cause, uint64_t requested, uint64_t available) const {
        constexpr const char* names[]{"undo", "records", "backing", "amm_pages"};
        static std::atomic_flag reported[std::size(names)]{};
        const auto i = static_cast<size_t>(cause);
        if (!reported[i].test_and_set(std::memory_order_relaxed))
            std::fprintf(stderr, "SCOPED_PRT_FAILURE reason=%s result=%08x requested=%" PRIu64
                         " available=%" PRIu64 " backing_bytes=%" PRIu64 " budget=%" PRIu64 "\n",
                         names[i], exhausted, requested, available, staged.used, staged.backing_budget);
        return exhausted;
    }

    void consume(uint64_t start, uint64_t size) {
        auto it = free.upper_bound(start);
        if (it == free.begin() || std::prev(it)->second < start + size)
            throw std::runtime_error("invalid_amm_pool_ownership");
        --it;
        const auto end = it->second;
        if (start == it->first) free.erase(it);
        else it->second = start;
        if (start + size < end) free.emplace(start + size, end);
    }

    void recycle(uint64_t start, uint64_t size) {
        auto stop = start + size;
        auto it = free.lower_bound(start);
        if (it != free.begin() && std::prev(it)->second == start) {
            start = std::prev(it)->first;
            free.erase(std::prev(it));
        }
        if (it != free.end() && it->first == stop) {
            stop = it->second;
            it = free.erase(it);
        }
        free.emplace_hint(it, start, stop);
    }

    // Apr.cpp _ammUnmapToPrt: require PRT membership throughout, return
    // committed pages to the pool, and preserve a GPU-only zero view.
    uint32_t unmap(uint64_t address, uint64_t end) {
        // Charge the entire logical cut even if zero chunks can be elided.
        // Automatic and explicit large mappings share the 8 GiB backing profile.
        const auto undo_limit = staged.backing_budget == ScopedMap::large_budget ? 512ull << 20 : 256ull << 20;
        uint64_t covered = 0;
        auto& ranges = staged.sparse;
        for (const auto& r : ranges) {
            const auto lo = std::max(address, r.address), hi = std::min(end, r.address + r.size);
            if (lo < hi) covered += hi - lo;
        }
        std::vector<ScopedMap::Mapping> keep;
        keep.reserve(staged.mappings.size() + 1);
        size_t remaining = 0;
        for (size_t i = 0; i < staged.mappings.size(); ++i) {
            const auto& m = staged.mappings[i];
            const auto lo = std::max(address, m.address), hi = std::min(end, m.address + m.size);
            if (lo >= hi) {
                keep.push_back(m);
            } else {
                if (m.flags != ScopedMap::prt_flag) return busy;
                const auto bytes = hi - lo;
                if (i < original) {
                    if (bytes > undo_limit - undo_bytes)
                        return reject(Cause::undo, bytes, undo_limit - undo_bytes);
                    removed.push_back({lo, bytes, {}});
                    undo_bytes += bytes;
                }
                if (lo > m.address)
                    keep.push_back({m.address, m.physical, lo-m.address, m.protection, m.flags, m.type_override});
                if (hi < m.address + m.size)
                    keep.push_back({hi, m.physical + (hi-m.address), m.address + m.size-hi,
                                    m.protection, m.flags, m.type_override});
                recycle(m.physical + (lo-m.address), bytes);
                staged.used -= bytes;
                covered += bytes;
            }
            if (i < original) remaining = keep.size();
        }
        if (covered != end-address) return busy;
        staged.mappings.swap(keep);
        original = remaining;
        // Coalesce adjacent sparse views so a later allocation can span the cut.
        auto first = std::ranges::lower_bound(ranges, address, {}, &cpu::PrtRange::address);
        if (first != ranges.begin() && std::prev(first)->address + std::prev(first)->size >= address)
            address = (--first)->address;
        auto last = first;
        while (last != ranges.end() && last->address <= end) {
            end = std::max(end, last->address + last->size);
            ++last;
        }
        const auto pos = ranges.erase(first, last);
        if (ranges.size() >= range_limit) return reject(Cause::records, 1, 0);
        ranges.insert(pos, cpu::PrtRange{address, end-address});
        return 0;
    }

public:
    ScopedPrt(const ScopedMap& mappings, const ScopedDirect& direct)
        : staged(mappings), original(mappings.mappings.size()) {
        for (const auto& b : direct.blocks) {
            if (!b.pooled) continue;
            if (!free.empty() && free.rbegin()->second == b.start) free.rbegin()->second = b.end;
            else free.emplace_hint(free.end(), b.start, b.end);
        }
        for (const auto& m : staged.mappings)
            if (m.flags == ScopedMap::prt_flag) consume(m.physical, m.size);
    }

    uint32_t stage(const std::array<uint64_t, 5>& packet, uint64_t base, uint64_t window) {
        const auto address = packet[1], size = packet[2];
        if (!base || address < base || !size || (address | size) % page ||
            size > window || address - base > window - size) return invalid;
        const auto end = address + size;
        auto& ranges = staged.sparse;
        if (uint32_t(packet[0]) == 28) return unmap(address, end);
        if (uint32_t(packet[0]) == 25) {
            // A replacement would discard committed data. Only create fresh views.
            if (staged.overlaps_virtual(address, size)) return busy;
            if (ranges.size() >= range_limit) return reject(Cause::records, 1, 0);
            const auto it = std::ranges::lower_bound(ranges, address, {}, &cpu::PrtRange::address);
            ranges.insert(it, cpu::PrtRange{address, size});
            return 0;
        }
        const auto type = uint32_t(packet[3]), prot = uint32_t(packet[3] >> 32);
        if (uint32_t(packet[0]) != 26 || packet[4] != 1019 || type > INT32_MAX ||
            type == 10 || type == 127 || (prot & ~0xc1u) != 0x32) return invalid;
        auto it = std::ranges::upper_bound(ranges, address, {}, &cpu::PrtRange::address);
        if (it == ranges.begin()) return busy;
        --it;
        const auto run_end = it->address + it->size;
        if (end > run_end) return busy;
        if (size > staged.remaining_backing())
            return reject(Cause::backing, size, staged.remaining_backing());
        if (address == it->address) it = ranges.erase(it);
        else {
            it->size = address - it->address;
            ++it;
        }
        if (end != run_end) {
            if (ranges.size() >= range_limit) return reject(Cause::records, 1, 0);
            ranges.insert(it, cpu::PrtRange{end, run_end - end});
        }
        for (auto at = address; at < end;) {
            if (free.empty()) return reject(Cause::amm_pages, (end - at) / page, 0);
            const auto [physical, stop] = *free.begin();
            const auto bytes = std::min(stop - physical, end - at);
            staged.mappings.push_back({at, physical, bytes, prot, ScopedMap::prt_flag, type});
            consume(physical, bytes);
            staged.used += bytes;
            at += bytes;
        }
        return 0;
    }

    bool removes(uint64_t address, uint64_t size) const {
        return std::ranges::any_of(removed, [&](const auto& r) {
            return ScopedMap::overlaps(address, size, r.address, r.size);
        });
    }

    void commit(cpu::Engine& engine, ScopedMap& live) {
        // With a single detach and no new backing, the engine can validate
        // the entire sparse replacement before discarding any guest bytes.
        static_assert(std::is_nothrow_move_assignable_v<ScopedMap>);
        if (removed.size() == 1 && original == staged.mappings.size() &&
            cpu::try_detach_prt(engine, removed.front().address, removed.front().size, staged.sparse)) {
            staged.changed();
            live = std::move(staged);
            return;
        }
        // Snapshot only committed cuts, never the sparse virtual window.
        // Finish every fallible read before removing any backing.
        const auto zeros = cpu::zero_snapshot();
        for (auto& cut : removed) {
            if (!engine.gpu_writable(cut.address, cut.size))
                throw std::runtime_error("invalid_amm_pool_mapping");
            cut.prior.reserve((cut.size + zeros.size() - 1) / zeros.size());
            for (size_t off = 0; off < cut.size; off += zeros.size()) {
                const auto n = std::min<size_t>(cut.size - off, zeros.size());
                const auto at = cut.address + off;
                auto& chunk = cut.prior.emplace_back();
                if (engine.memory().compare_snapshot(at, zeros.first(n)).value_or(false)) continue;
                chunk = std::make_unique_for_overwrite<uint8_t[]>(n);
                if (engine.memory().read(at, {chunk.get(), n}) != cpu::CopyResult::ok)
                    throw std::runtime_error("invalid_amm_pool_mapping");
            }
        }
        size_t installed = original, detached = 0;
        try {
            for (const auto& cut : removed) {
                engine.unmap_data(cut.address, cut.size);
                ++detached;
            }
            while (installed < staged.mappings.size()) {
                const auto& m = staged.mappings[installed];
                DirectView{m.address, m.size, m.protection}.install(engine);
                ++installed;
            }
            engine.set_prt_ranges(staged.sparse);
        } catch (...) {
            while (installed > original) {
                const auto& m = staged.mappings[--installed];
                engine.unmap_data(m.address, m.size);
            }
            if (detached) {
                while (detached) {
                    const auto& cut = removed[--detached];
                    engine.map(cut.address, cut.size, 6);
                    size_t off = 0;
                    for (const auto& chunk : cut.prior) {
                        const auto n = std::min<size_t>(cut.size - off, zeros.size());
                        const auto* data = chunk ? chunk.get() : zeros.data();
                        if (engine.memory().write(cut.address + off, {data, n}) != cpu::CopyResult::ok)
                            throw std::runtime_error("amm_mapping_rollback_failed");
                        off += n;
                    }
                }
                // Restore each original permission interval, including both
                // survivors of a partial unmap, for subsequent whole-run frees.
                for (const auto& m : live.mappings)
                    if (m.flags == ScopedMap::prt_flag && removes(m.address, m.size))
                        engine.protect_data(m.address, m.size, 6);
            }
            throw;
        }
        staged.changed();
        live = std::move(staged);
    }

    // Restore sparse state alongside the CPU archive. The backend serializes
    // committed pages, so never map them a second time.
    template<class A>
    static void checkpoint(A& ar, cpu::Engine& engine, ScopedMap& live, const ScopedDirect& direct,
                           uint64_t base, uint64_t window) {
        uint64_t count = live.sparse.size();
        ar(count);
        if (count > range_limit) throw std::runtime_error("checkpoint_prt_limit");
        if (ar.loading()) live.sparse.resize(count);
        uint64_t previous = base;
        for (auto& r : live.sparse) {
            ar(r.address, r.size);
            if (!base || !r.size || (r.address | r.size) % page || r.address < previous ||
                r.size > window || r.address - base > window - r.size)
                throw std::runtime_error("checkpoint_prt_range");
            previous = r.address + r.size;
        }
        for (const auto& m : live.mappings) {
            if (m.flags != ScopedMap::prt_flag) continue;
            if (!base || m.address < base || m.size > window || m.address - base > window - m.size ||
                m.type_override == UINT32_MAX || !direct.amm_contains(m.physical, m.size) ||
                !engine.gpu_writable(m.address, m.size)) throw std::runtime_error("checkpoint_prt_mapping");
        }
        if (ar.loading()) {
            ScopedPrt validated(live, direct);
            if (count) engine.set_prt_ranges(live.sparse);
        }
    }
};
}
