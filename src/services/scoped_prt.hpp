#pragma once

#include "services/scoped_map.hpp"
#include "services/scoped_vm.hpp"
#include <map>

namespace ps5::services {
// AnyPS5 7251c7a8 libkernel/Apr/src/Apr.cpp:666-734 and Apr/include/AmmPool.hpp.
// Plan a submission against a private copy. Unbacked spans are GPU zero
// views, never CPU mappings. Only new physical runs consume the byte budget.
class ScopedPrt {
    static constexpr uint64_t page = ScopedDirect::page;
    static constexpr uint32_t invalid = 0x80020016, busy = 0x80020010, exhausted = 0x8002000c;
    static constexpr size_t range_limit = 65536;
    ScopedMap staged;
    size_t original;
    std::map<uint64_t, uint64_t> free; // Physical start -> exclusive end.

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
        if (uint32_t(packet[0]) == 25) {
            // A replacement would discard committed data. Only create fresh views.
            if (staged.overlaps_virtual(address, size)) return busy;
            if (ranges.size() >= range_limit) return exhausted;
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
        if (size > staged.active_budget - staged.used) return exhausted;
        if (address == it->address) it = ranges.erase(it);
        else {
            it->size = address - it->address;
            ++it;
        }
        if (end != run_end) {
            if (ranges.size() >= range_limit) return exhausted;
            ranges.insert(it, cpu::PrtRange{end, run_end - end});
        }
        for (auto at = address; at < end;) {
            if (free.empty()) return exhausted;
            const auto [physical, stop] = *free.begin();
            const auto bytes = std::min(stop - physical, end - at);
            staged.mappings.push_back({at, physical, bytes, prot, ScopedMap::prt_flag, type});
            consume(physical, bytes);
            staged.used += bytes;
            at += bytes;
        }
        return 0;
    }

    void commit(cpu::Engine& engine, ScopedMap& live) {
        size_t installed = original;
        try {
            while (installed < staged.mappings.size()) {
                const auto& m = staged.mappings[installed];
                engine.map(m.address, m.size, 6);
                ++installed;
                engine.protect_data(m.address, m.size, 6);
            }
            engine.set_prt_ranges(staged.sparse);
        } catch (...) {
            while (installed > original) {
                const auto& m = staged.mappings[--installed];
                engine.unmap_data(m.address, m.size);
            }
            throw;
        }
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
