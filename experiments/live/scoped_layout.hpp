#pragma once

#include "provider_catalog.hpp"
#include "startup_mapping.hpp"
#include "services/scoped_agc.hpp"

#include <algorithm>
#include <array>

namespace ps5::runtime::live_profile {
inline constexpr uint64_t scoped_fs = main_thread_fs;
inline constexpr uint64_t scoped_stack_size = 8u << 20;

namespace scoped_detail {
// Keep the probe and live entry on the same half-open reservation boundaries.
inline bool needs_locale(const loader::Plan& plan) {
    return std::ranges::any_of(plan.bindings, [](const auto& binding) {
        // Optional Web API fields can return the NUL byte of the immutable guest locale.
        if (binding.value >= web_model_first && binding.value < web_model_end &&
            std::ranges::count(services::web_query_nids, std::string_view(binding.symbol).substr(0, 11)))
            return true;
        return binding.value >= locale_first_trap && binding.value < locale_first_trap + 2 * locale_nids.size();
    });
}

inline void reserve_runtime(StartupHeap arenas, uint64_t tls_pages, bool locale, auto reserve) {
    reserve(services::ScopedVm::base, services::ScopedVm::end, "virtual_memory");
    reserve(scoped_fs - tls_pages, scoped_fs + page, "main_tls");
    reserve(guard, guard + page, "guard");
    if (locale) reserve(locale_base, locale_base + page, "locale");
    reserve(scoped_errno_address, scoped_errno_address + page, "errno");
    reserve(object_base, object_base + services::NativeObjects::extent, "native_objects");
    reserve(traps, traps + 4 * page, "service_traps");
    reserve(services::Heap::base, services::Heap::base + services::Heap::capacity, "primary_heap");
    if (auto bytes = secondary_bytes(arenas))
        reserve(services::Heap::secondary_base, services::Heap::secondary_base + bytes, "secondary_heap");
    reserve(top - scoped_stack_size - page, top, "stack_and_guard");
}

inline constexpr std::array defaults_traps{user_trap + 68, user_trap + 70};

inline void reserve_defaults(auto reserve) {
    // Defaults::map uses a descriptor, gap and five data/guard pairs.
    constexpr uint64_t extent = 12 * 0x4000;
    auto add = [&](uint64_t base, const char* name) { reserve(base, base + extent, name); };
    add(services::Defaults::public_base, "defaults_public");
    add(services::Defaults::internal_base, "defaults_internal");
    add(services::ScopedAgc::public_base, "agc_public");
    add(services::ScopedAgc::internal_base, "agc_internal");
}

// The caller has already checked the biased extent. A writable tail just
// before an inaccessible segment must not be rounded into that reservation.
inline uint64_t segment_end(const loader::Mapping& image, const loader::Segment& s, uint64_t& tail) {
    const auto end = image.bias + s.vaddr + s.memsz;
    if (!s.flags) return end;
    const auto rounded = (end + page - 1) & ~(page - 1);
    if (rounded != end && std::ranges::any_of(image.module.segments, [&](const auto& other) {
            return !other.flags && other.memsz && other.vaddr >= s.vaddr + s.memsz &&
                   other.vaddr < rounded - image.bias;
        })) {
        if (tail || s.flags != 6 || end < page) throw std::runtime_error("unsupported_scoped_tail");
        tail = end;
        return end;
    }
    return rounded;
}
}
}
