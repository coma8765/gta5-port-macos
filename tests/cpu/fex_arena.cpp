#include "../../src/cpu/fex_memory.hpp"
#include <algorithm>
#include <cerrno>
#include <unistd.h>

using namespace ps5::cpu;

namespace {
constexpr uint64_t page = 4096, span = 4 * page, high = 1ull << 40;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void exercise(FexMemory& memory, uint64_t base, uint8_t* backing) {
    FexMemory::Window window;
    const auto address = base + 3 * page + 7;
    auto* checked = window.access<true>(memory, address, 8);
    check(checked && checked == memory.lookup(address, 8, 6), "missing shared grant");
    window.borrow_writable(memory, [&](auto start, auto size, auto* host) {
        check(start == base && size == span && host == backing, "wrong segment");
        const auto offset = address - start;
        check(offset <= size - 8 && host + offset == checked, "wrong offset");
        host[offset] = 19;
    });
    check(*checked == 19, "borrowed store invisible");

    // Four software permissions can coexist on a single 16 KiB host page.
    memory.protect(base + page, page, 4);
    memory.protect(base + 2 * page, page, FexMemory::gpu_only);
    const std::array fences{GpuWriteRange{address, 1}};
    memory.fence_gpu_pages(fences);
    const auto mixed = memory.probe_arena();
    const uint64_t modified = base == high ? 2 : 1;
    const bool subpages = uint64_t(getpagesize()) > page;
    check(mixed.gpu_only_pages == modified &&
          mixed.mixed == (subpages ? modified : 0),
          "mixed guest permissions");

    check(!window.access<false>(memory, address, 1) &&
          !window.access<false>(memory, base + 2 * page, 1) &&
          !window.access<true>(memory, base + page - 1, 2) &&
          window.access<false>(memory, base + page - 1, 2) == backing + page - 1 &&
          window.access<true>(memory, base, 1) == backing, "stale segment grant");
    memory.release_gpu_pages();
    check(window.access<false>(memory, address, 1) == checked && *checked == 19, "lost backing");
    memory.unmap_data(base + page, page, [] {});
    check(!window.access<false>(memory, base + page, 1), "hole in shared host page");
    const auto hole = memory.probe_arena();
    check(hole.partial == (subpages ? 1 : 0), "missing subpage hole");
    auto* replacement = memory.map(base + page, page, 6);
    const auto remap = memory.probe_arena();
    check(remap.split == (subpages ? modified : 0) &&
          !remap.partial, "missing split backing");
    check(!*replacement && !window.access<false>(memory, base + page - 1, 2) &&
          window.access<true>(memory, base + page, 1) == replacement, "remap crossed allocations");
}
}

int main() {
    FexMemory memory;
    auto* low = memory.map(0, span, 6);
    auto* upper = memory.map(high, span, 6);
    low[0] = 17;
    upper[0] = 18;
    const auto probe = memory.probe_arena();
    probe.report();
    check(probe.extent == high + span && probe.mapped == 2 * span && probe.spans == 2,
          "sparse geometry");
    for (const auto& t : probe.contiguous)
        check(t.reservations == t.released && (t.error || t.reservations == 1),
              "contiguous cleanup");
    for (const auto& t : probe.segmented)
        check(!t.error && t.reservations == 2 && t.released == 2 &&
              t.rss_before > 0 && t.rss_reserved > 0, "segmented cleanup");

    // No single C++ object can cover this synthetic guest extent.
    memory.map(1ull << 63, span, 6);
    const auto segments = memory.probe_arena();
    segments.report();
    for (const auto& t : segments.contiguous)
        check(t.error == EOVERFLOW && !t.reservations, "oversized extent accepted");
    for (const auto& t : segments.segmented)
        check(!t.error && t.reservations == 3 && t.released == 3 &&
              t.reserved == 3 * std::max<uint64_t>(span, getpagesize()), "segment fallback");
    check(memory.lookup(0, 1, 6) == low && *low == 17 &&
          memory.lookup(high, 1, 6) == upper && *upper == 18, "probe changed live mappings");
    exercise(memory, 0, low);
    exercise(memory, high, upper);
    const std::array reads{GpuWriteRange{high, 1}};
    memory.watch_gpu_reads(reads);
    memory.watch_gpu_reads({});
    memory.watch_gpu_reads({});
    memory.map(2 * high, span, 6);
    memory.discard_unpublished(2 * high, span);
    const auto& a = memory.arena_activity;
    check(a.maps == 6 && a.rollbacks == 1 && a.unmaps == 2 && a.protects == 4 && a.fences == 2 &&
          a.releases == 2 && a.write_ranges == 2 && a.watches == 2 && a.read_ranges == 1, "mapping churn");
}
