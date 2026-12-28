#include "../../src/cpu/fex_memory.hpp"
#include <algorithm>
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
    check(!window.access<false>(memory, address, 1) &&
          !window.access<false>(memory, base + 2 * page, 1) &&
          !window.access<true>(memory, base + page - 1, 2) &&
          window.access<false>(memory, base + page - 1, 2) == backing + page - 1 &&
          window.access<true>(memory, base, 1) == backing, "stale segment grant");
    memory.release_gpu_pages();
    check(window.access<false>(memory, address, 1) == checked && *checked == 19, "lost backing");
    memory.unmap_data(base + page, page, [] {});
    check(!window.access<false>(memory, base + page, 1), "hole in shared host page");
    auto* replacement = memory.map(base + page, page, 6);
    check(!*replacement && !window.access<false>(memory, base + page - 1, 2) &&
          window.access<true>(memory, base + page, 1) == replacement, "remap crossed allocations");
}
}

int main() {
    FexMemory memory;
    auto* low = memory.map(0, span, 6);
    auto* upper = memory.map(high, span, 6);
    const auto probe = memory.probe_arena();
    probe.report();
    check(probe.extent == high + span && probe.mapped == 2 * span &&
          probe.success && probe.reservations == (probe.zero_based ? 1 : 2) &&
          probe.rss_before > 0 && probe.rss_reserved > 0, "failed sparse probe");

    // Force the segment fallback even on a host with ample address space.
    // No single C++ object can cover this synthetic guest extent.
    memory.map(1ull << 63, span, 6);
    const auto segments = memory.probe_arena();
    segments.report();
    check(!segments.zero_based && segments.success && segments.reservations == 3 &&
          segments.reserved == 3 * std::max<uint64_t>(span, getpagesize()), "segment fallback");
    exercise(memory, 0, low);
    exercise(memory, high, upper);
}
