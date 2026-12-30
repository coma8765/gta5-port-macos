#pragma once

#include "loader/native_tls.hpp"
#include "services/heap.hpp"
#include "services/native_objects.hpp"
#include "services/scoped_vm.hpp"

namespace ps5::runtime::live_profile {
inline constexpr uint64_t page = 4096, object = 0x61000000, guard = object + page;
inline constexpr uint64_t traps = 0x70000000, first = traps + 3, callbacks = traps + page, top = 0x7fff0000;
// Additional object and trampoline storage owned by the session.
inline constexpr uint64_t object_base = 0x62000000;
inline constexpr uint64_t locale_base = guard + page;
// One writable errno slot per registered context in a reserved session page.
// libkernel __error, ps5rs 6122a08e.
inline constexpr uint64_t scoped_errno_address = locale_base + page;
inline constexpr uint64_t scoped_fs = loader::main_thread_fs;
inline constexpr uint64_t scoped_stack_size = 8u << 20;

enum class StartupHeap { primary, extended, expanded };

inline constexpr uint64_t secondary_bytes(StartupHeap arenas) {
    if (arenas == StartupHeap::primary) return 0;
    return arenas == StartupHeap::expanded ? services::Heap::expanded_capacity : services::Heap::secondary_capacity;
}

namespace scoped_detail {
inline constexpr loader::AddressRange locale_page{locale_base, locale_base + page};

inline constexpr loader::AddressRange main_tls_templates(uint64_t pages) {
    return {scoped_fs - pages, scoped_fs};
}

// Keep the probe and live entry on the same half-open reservation boundaries.
inline void reserve_runtime(StartupHeap arenas, uint64_t tls_pages, bool locale, auto reserve) {
    reserve(services::ScopedVm::base, services::ScopedVm::end, "virtual_memory");
    const auto tls = main_tls_templates(tls_pages);
    reserve(tls.start, tls.end + loader::NativeTls::page, "main_tls");
    reserve(guard, guard + page, "guard");
    if (locale) reserve(locale_page.start, locale_page.end, "locale");
    reserve(scoped_errno_address, scoped_errno_address + page, "errno");
    reserve(object_base, object_base + services::NativeObjects::extent, "native_objects");
    reserve(traps, traps + 4 * page, "service_traps");
    reserve(services::Heap::base, services::Heap::base + services::Heap::capacity, "primary_heap");
    if (auto bytes = secondary_bytes(arenas))
        reserve(services::Heap::secondary_base, services::Heap::secondary_base + bytes, "secondary_heap");
    reserve(top - scoped_stack_size - page, top, "stack_and_guard");
}
}

// Static workers are prepared before the session chooses its heap size.
// Use one placement valid for both layouts. Only the selected capacity is
// mapped and checked at startup.
inline std::vector<loader::AddressRange> native_reservations() {
    std::vector<loader::AddressRange> ranges;
    scoped_detail::reserve_runtime(StartupHeap::expanded, 0, false,
        [&](uint64_t start, uint64_t end, const char*) { ranges.push_back({start, end}); });
    return ranges;
}
}
