#include "../../src/cpu/fex_memory.hpp"
#include "../../src/cpu/gpu_lease.hpp"
#include <algorithm>
#include <cerrno>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <thread>
#include <unistd.h>

using namespace ps5::cpu;

namespace {
constexpr uint64_t page = 4096, span = 4 * page, high = 1ull << 40;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void rights() {
    constexpr auto limit = 1ull << 31;
    FexMemory m;
    check(m.reserve_arena(), "rights reservation");
    auto* data = m.map(0, 3 * span, 6);
    auto* last = m.map(limit - span, span, 4);
    if (getpagesize() != int(span)) {
        check(!m.arena_access<false>(0, 1), "unsupported host granule");
        return;
    }
    check(m.arena_access<true>(page - 1, 8) == data + page - 1 &&
          m.arena_access<false>(limit - 8, 8) == last + span - 8 &&
          !m.arena_access<true>(limit - 8, 8) &&
          !m.arena_access<false>(limit - 7, 8) &&
          !m.arena_access<true>(span - 1, 2) && !m.arena_access<false>(0, 0) &&
          !m.arena_access<false>(0, UINT_MAX) && !m.arena_access<false>(limit, 1) &&
          !m.arena_access<false>(UINT64_MAX, 2), "arena width or domain");
    auto* prefix = m.map(4 * span, span + page, 6);
    check(m.arena_access<true>(5 * span - 1, 1) == prefix + span - 1 &&
          !m.arena_access<false>(5 * span, 1) && !m.lookup(5 * span + page, 1, 4),
          "rounded tail exposed guest bytes");
    auto* neighbor = m.map(5 * span + page, span - page, 6);
    check(neighbor != prefix + span + page && !m.arena_access<false>(5 * span + page, 1),
          "padding became an alias");
    m.discard_unpublished(4 * span, span + page);
    check(!m.arena_access<false>(4 * span, 1) && m.lookup(5 * span + page, 1, 6) == neighbor,
          "tail rollback changed neighbor");
    m.discard_unpublished(5 * span + page, span - page);
    m.protect(page, page, 4);
    check(!m.arena_access<false>(0, 1) && !m.arena_access<true>(page, 1) &&
          m.lookup(0, 1, 6) == data && m.arena_access<true>(span, 1) == data + span,
          "mixed rights spread to neighboring page");
    m.protect(page, page, FexMemory::gpu_only);
    check(!m.arena_access<false>(page, 1), "GPU-only admission");
    m.protect(page, page, 6);
    check(m.arena_access<true>(0, 1) == data, "uniform rights not restored");

    const std::array watch{GpuWriteRange{span - 1, 2}};
    m.watch_gpu_reads(watch);
    const std::array ticket{GpuWriteRange{span + 8, 8, 7}};
    m.fence_gpu_pages(ticket);
    check(!m.arena_access<false>(0, 8) && !m.arena_access<true>(span, 8),
          "crossing watch admitted");
    m.watch_gpu_reads({});
    // The owner hands dispatch to a worker only after publishing fences.
    // The pending result can change while unrelated dispatch proceeds.
    std::thread worker([&] {
        check(!m.arena_access<false>(span + 8, 8) && !m.arena_access<true>(span, 1) &&
              m.arena_access<true>(0, 1) == data, "stale worker grant");
        *m.arena_access<true>(2 * span, 1) = 29;
    });
    data[span + 8] = 41;
    worker.join();
    m.release_gpu_pages();
    check(*m.arena_access<false>(span + 8, 1) == 41 && data[2 * span] == 29,
          "missing retired result");

    m.watch_gpu_reads(watch);
    m.fence_gpu_pages(ticket);
    m.release_gpu_pages();
    m.protect(span, span, 4);
    check(!m.arena_access<false>(span, 1), "watch lost during release or protect");
    m.watch_gpu_reads({});
    check(m.arena_access<false>(span, 1) == data + span && !m.arena_access<true>(span, 1),
          "release widened rights");
    m.unmap_data(page, page, [] {});
    check(!m.arena_access<false>(0, 1) && !m.arena_access<false>(page, 1), "hole admitted");
    m.map(page, page, 6);
    m.protect(0, span, 6);
    check(!m.arena_access<false>(0, 1) && m.arena_access<false>(span, 1) == data + span,
          "split backing treated as one object");
    m.discard_unpublished(limit - span, span);
    check(!m.arena_access<false>(limit - 1, 1), "stale rollback grant");
}

void private_segment() {
    if (getpagesize() != int(span)) return;
    FexMemory m;
    check(m.reserve_arena(), "private reservation");
    m.map(high + page, page, 4);
    m.map(0, page, 4);
    m.map(page, page, 6);
    m.map(2 * page, page, 5);
    m.map_gpu_only(3 * page, page);
    m.map(span + page, 2 * page, 4);
    m.unmap_data(span + 2 * page, page, [] {});
    m.protect(span + page, page, 4);
    for (auto a : {high + page, uint64_t{0}, page, 2 * page, 3 * page, span + page})
        check(!m.arena_access<false>(a, 1), "unsupported private page");
    const auto start = 2 * span + page, end = start + page;
    auto* data = m.map(start, page, 4);
    data[0] = 17;
    m.map(end, page, 4);
    check(m.arena_access<false>(start, 8) == data && !m.arena_access<true>(start, 1) &&
          m.arena_access<false>(end - 8, 8) == data + page - 8 &&
          !m.arena_access<false>(end - 7, 8) && !m.arena_access<false>(start - 1, 2) &&
          !m.arena_access<false>(end, 1) && !m.arena_access<false>(start, UINT_MAX) &&
          !m.arena_access<false>(start, 0) && !m.arena_access<false>(high + start, 1),
          "private segment bounds");
    m.protect(start, page, 6);
    check(!m.arena_access<false>(start, 1) && !m.arena_access<true>(start, 1) &&
          m.lookup(start, 1, 6) == data, "writable private grant");
    m.protect(start, page, FexMemory::gpu_only);
    check(!m.arena_access<false>(start, 1), "device-only private grant");
    m.protect(start, page, 4);
    check(m.arena_access<false>(start, 1) == data, "private protect restore");

    const std::array watch{GpuWriteRange{end - 1, 1}};
    const std::array ticket{GpuWriteRange{start, 1, 9}};
    m.watch_gpu_reads(watch);
    m.fence_gpu_pages(ticket);
    m.watch_gpu_reads({});
    check(!m.arena_access<false>(end - 1, 1), "lost private fence");
    m.watch_gpu_reads(watch);
    m.release_gpu_pages();
    check(!m.arena_access<false>(start, 1), "lost private watch");
    m.watch_gpu_reads({});
    try {
        m.unmap_data(start, page, [&] {
            check(!m.arena_access<false>(start, 1), "private detach exposed grant");
            throw std::bad_alloc();
        });
        check(false, "private detach unexpectedly succeeded");
    } catch (const std::bad_alloc&) {}
    check(m.arena_access<false>(start, 1) == data, "failed private detach lost grant");
    auto lease = m.shared_span(start, 1, false).value();
    m.watch_gpu_reads(watch);
    m.watch_gpu_reads({});
    check(!m.arena_access<false>(start, 1), "leased private page regranted");
    m.unmap_data(start, page, [] {});
    check(!m.arena_access<false>(start, 1), "detached private grant");
    m.watch_gpu_reads(watch);
    auto* fresh = m.map(start, page, 4);
    check(!m.arena_access<false>(start, 1) && fresh != data && *data == 17 && !*fresh,
          "private remap aliased old lease");
    m.watch_gpu_reads({});
    check(m.arena_access<false>(start, 1) == fresh, "private remap lost grant");
    m.discard_unpublished(start, page);
    check(!m.arena_access<false>(start, 1), "private rollback retained grant");
}

void lease_handoff() {
    FexMemory m;
    check(m.reserve_arena(), "lease reservation");
    for (unsigned i = 0; i < 32; ++i) {
        auto* original = m.map(0, span, 6);
        *original = 13;
        auto lease = m.shared_span(0, span, true).value();
        m.unmap_data(0, span, [] {});
        // Only the lease destructor races the owner. Either ordering may
        // select a different backing, but only the new bytes can be seen.
        std::thread retire([pin = std::move(lease.owner)]() mutable { pin.reset(); });
        auto* current = m.map(0, span, 6);
        retire.join();
        auto* granted = m.arena_access<true>(0, 1);
        check(!*current && (!granted || granted == current), "remap followed stale lease");
        m.unmap_data(0, span, [] {});
    }
}

void activation_failure() {
    FexMemory memory(span);
    check(memory.reserve_arena(), "fault fixture reservation");
    auto* slot = memory.map(0, span, 6);
    memory.discard_unpublished(0, span);
    // Cap only this retired private slot. The next activation has to
    // refuse even though it passes alignment and ownership checks.
    check(mach_vm_protect(mach_task_self(), reinterpret_cast<mach_vm_address_t>(slot),
                          span, true, VM_PROT_NONE) == KERN_SUCCESS, "cannot limit slot");
    auto* fallback = memory.map(0, span, 6);
    check(fallback != slot && !memory.arena_access<true>(0, 1) && memory.arena_activity.failures == 1 &&
          memory.lookup(0, span, 6) == fallback, "failed activation exposed reservation");
    bool refused = false;
    try {
        memory.map(span, span, 6);
    } catch (const std::runtime_error&) {
        refused = true;
    }
    check(refused && !memory.lookup(span, 1, 4) && memory.mapped_bytes() == span, "budget leaked mapping");
    memory.unmap_data(0, span, [] {});
    check(reinterpret_cast<uintptr_t>(memory.map(span, span, 6)) ==
          reinterpret_cast<uintptr_t>(slot) + span, "neighbor reservation lost");
}

void shared_backing() {
    GpuLease lease;
    {
        FexMemory memory(8 * span);
        check(memory.reserve_arena() && !memory.reserve_arena(), "arena reservation");
        auto* base = memory.map(0, span, 6);
        auto* other = memory.map(3 * span, span, 4);
        check(reinterpret_cast<uintptr_t>(base) + 3 * span == reinterpret_cast<uintptr_t>(other),
              "missing guest-relative placement");
        memory.map(high, span, 6);
        memory.map(5 * span, span, 5);
        memory.map_gpu_only(6 * span, span);
        if (uint64_t(getpagesize()) > page) memory.map(7 * span, page, 6);
        const auto& stats = memory.arena_activity;
        check(stats.reserved && stats.admitted == 2 && stats.admitted_bytes == 2 * span &&
              !stats.failures, "unsupported admission");
        FexMemory::Window window;
        auto* pinned = window.access<true>(memory, 0, 1);
        check(pinned == base, "missing grant");
        pinned[0] = 83;
        try {
            memory.unmap_data(0, span, [] { throw std::bad_alloc(); });
            check(false, "accepted failed detach");
        } catch (const std::bad_alloc&) {}
        check(memory.lookup(0, 1, 6) == pinned && *pinned == 83, "lost failed detach");
        auto pin = [&] {
            const auto s = memory.shared_span(0, span, true).value();
            return GpuLease{s.owner, s.generation, 0, s.host_length, s.guest_length,
                            s.offset, s.size, s.base};
        };
        lease = pin();
        memory.unmap_data(0, span, [] {});
        auto* replacement = memory.map(0, span, 6);
        check(replacement != pinned && !*replacement && *lease.data() == 83 &&
              !memory.arena_access<false>(0, 1) &&
              !memory.current_span(lease, true) && stats.failures == 1 &&
              window.access<true>(memory, 0, 1) == replacement, "lease reused before retirement");
        lease = {};
        memory.unmap_data(0, span, [] {});
        check(memory.map(0, span, 6) == base && !*base, "retired slot not zeroed");
        base[span - 1] = 91;
        memory.discard_unpublished(0, span);
        check(!window.access<true>(memory, 0, 1) && memory.map(0, span, 6) == base &&
              !base[span - 1], "rollback left dirty pages");
        *base = 58;
        lease = pin();
    }
    check(*lease.data() == 58, "arena freed with a live GPU lease");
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
    rights();
    private_segment();
    lease_handoff();
    activation_failure();
    shared_backing();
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
