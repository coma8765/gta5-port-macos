#pragma once

#include "profile.hpp"
#include "runtime/native_startup.hpp"
#include "ps5/cpu.hpp"

#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// Each profile validates its reserved ranges before installation. Only the
// approved extent may be backed, including any partial writable final page.
inline void map_startup_segment(cpu::Engine& engine, uint64_t start, const loader::Segment& segment,
                                std::span<const uint8_t> file, uint64_t extent) {
    if (!extent || extent > UINT64_MAX - start || (extent % page && segment.flags != 6) ||
        segment.filesz > extent || segment.offset > file.size() || segment.filesz > file.size() - segment.offset)
        throw std::runtime_error("invalid_startup_segment");
    const auto full = extent & ~(page - 1);
    if (full) engine.map(start, full, segment.flags);
    if (extent > full) engine.map_tail(start + full, extent - full);
    if (segment.filesz) engine.write(start, file.subspan(segment.offset, segment.filesz));
}

enum class StartupHeap { primary, extended, expanded };

inline constexpr uint64_t secondary_bytes(StartupHeap arenas) {
    if (arenas == StartupHeap::primary) return 0;
    return arenas == StartupHeap::expanded ? services::Heap::expanded_capacity : services::Heap::secondary_capacity;
}

inline void map_startup_heap(cpu::Engine& engine, StartupHeap arenas) {
    using services::Heap;
    static_assert(Heap::secondary_base >= services::DirectMemory::base + services::DirectMemory::capacity);
    static_assert(Heap::secondary_base + Heap::expanded_capacity <= main_thread_fs - (1u << 20));
    engine.map(Heap::base, Heap::capacity, 6);
    if (const auto size = secondary_bytes(arenas)) engine.map(Heap::secondary_base, size, 6);
}
}
