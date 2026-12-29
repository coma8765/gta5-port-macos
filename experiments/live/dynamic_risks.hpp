#pragma once
#include "mapping_inventory.hpp"
#include "services/allocation.hpp"
#include "services/batch4.hpp"
#include "services/scoped_system_extra.hpp"
#include "services/scoped_batch.hpp"

namespace ps5::runtime::live_profile::mapping_inventory {
// An import is evidence of a possible operation only. Count symbols rather
// than relocation slots and include lazy imports from every planned image.
inline void dynamic_risks(std::ostream& out, const loader::Plan& plan) {
    size_t heap = 0, vm = 0, direct = 0, map = 0, deferred = 0;
    using services::Batch4;
    constexpr auto donation = Batch4::imports[Batch4::GiveMemory];
    for (const auto& image : plan.modules) {
        const auto& tags = image.native_imports;
        for (const auto& ref : tags.symbols) {
            const auto& module = tags.modules.at(ref.module).dependency;
            const auto& nid = ref.nid;
            if (module == "libc.prx" && std::ranges::count(services::allocation_nids, nid)) ++heap;
            else if (module == donation.module && nid == donation.nid) ++direct;
            else if (module != "libkernel.prx") continue;
            else if (nid == services::reserve_virtual_range_nid || nid == services::munmap_nid) ++vm;
            else if (nid == services::scoped_direct_nids[1] || nid == services::scoped_direct_nids[2] ||
                     nid == services::system_extra_nids[4]) ++direct;
            else if (nid == services::scoped_map_nid || nid == services::direct_map_nid ||
                     nid == services::scoped_batch_nid || nid == services::system_extra_nids[7]) ++map;
            else continue;
            if (!ref.eager) ++deferred;
        }
    }
    out << R"({"runtime_observed":false,"imports":{"heap":)" << heap
        << R"(,"virtual":)" << vm << R"(,"direct":)" << direct
        << R"(,"map":)" << map << R"(,"deferred":)" << deferred << '}';
    auto spans = segments(plan);
    std::ranges::sort(spans, {}, &Span::start);
    // Union the image intersections, even when page padding overlaps. This
    // describes placement pressure, never permission to use part of an arena.
    auto arena = [&](const char* name, uint64_t start, uint64_t end) {
        uint64_t cursor = start, occupied = 0, largest = 0;
        for (const auto& s : spans) {
            if (s.start >= end) break;
            if (s.end <= cursor) continue;
            const auto lo = std::max(cursor, s.start);
            largest = std::max(largest, lo - cursor);
            cursor = std::min(end, s.end);
            occupied += cursor - lo;
        }
        out << ",\"" << name << R"(":{"capacity_bytes":)" << end - start
            << R"(,"image_overlap_bytes":)" << occupied
            << R"(,"largest_gap_bytes":)" << std::max(largest, end - cursor) << '}';
    };
    using Heap = services::Heap;
    arena("primary_heap", Heap::base, Heap::base + Heap::capacity);
    arena("secondary_default", Heap::secondary_base, Heap::secondary_base + secondary_bytes(StartupHeap::extended));
    arena("secondary_extended", Heap::secondary_base, Heap::secondary_base + secondary_bytes(StartupHeap::expanded));
    arena("virtual_memory", services::ScopedVm::base, services::ScopedVm::end);
    out << '}';
}
}
