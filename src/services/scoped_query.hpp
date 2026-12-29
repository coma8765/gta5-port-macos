#pragma once

#include "services/scoped_direct.hpp"
#include "services/scoped_map.hpp"
#include "services/scoped_vm.hpp"

#include <cstddef>

namespace ps5::services {
// AnyPS5 7251c7a8 libkernel/DirectMemory/Export.cpp:545-657,
// DirectMemory.cpp:1437-1449,2278-2303 and SceTypes.hpp:157-179.
// Only query guest VM reservations and their installed direct mappings.
inline uint32_t scoped_virtual_query(cpu::GuestMemory& memory, const cpu::Registers& r,
                                     const ScopedVm& vm, const ScopedMap& mappings,
                                     const ScopedDirect& direct) {
    constexpr uint32_t invalid = 0x80020016, denied = 0x8002000d, fault = 0x8002000e;
    const auto flags = uint32_t(r.rsi);
    if (flags > 1 || r.rdi >= 0x800000004000ull) return invalid;
    if (r.rdi >= 0x800000000000ull) return denied;

    static_assert(std::endian::native == std::endian::little);
    struct Info {
        uint64_t start, end, offset;
        uint32_t protection, memory_type;
        uint8_t flags, name[32], gpu_mask_id, reserved[6];
    };
    static_assert(sizeof(Info) == 72 && offsetof(Info, name) == 33);
    Info info{};
    if (!vm.query_range(r.rdi, flags == 1, info.start, info.end)) return denied;
    const auto at = std::max(r.rdi, info.start);
    // Fixed mappings carve committed intervals out of a reservation. The
    // map owner stores insertion order, so clip both sides of a hole.
    for (const auto& m : mappings.query_mappings()) {
        if (m.address >= info.end || m.address + m.size <= info.start) continue;
        if (at < m.address) {
            info.end = m.address;
        } else if (at >= m.address + m.size) {
            info.start = m.address + m.size;
        } else {
            if (!vm.contains(m.address, m.size)) return denied;
            if (m.flags == ScopedMap::prt_flag) {
                if (!direct.amm_contains(m.physical, m.size) || m.type_override == UINT32_MAX) return denied;
            } else if (!direct.query_type(m.physical, m.size, info.memory_type)) return denied;
            if (m.type_override != UINT32_MAX) info.memory_type = m.type_override;
            info.start = m.address;
            info.end = m.address + m.size;
            info.offset = m.physical;
            info.protection = m.protection | ((m.protection & 0x282u) >> 1);
            info.flags = 0x12; // is_direct | is_committed
            break;
        }
    }
    // GPU-readable zero pages have no committed direct-memory offset.
    for (const auto& range : mappings.sparse_ranges()) {
        const auto end = range.address + range.size;
        if (range.address >= info.end || end <= info.start) continue;
        if (at < range.address) info.end = range.address;
        else if (at >= end) info.start = end;
        else {
            info.start = range.address;
            info.end = end;
            info.protection = 0x10;
            info.flags = 1; // is_flexible
            break;
        }
    }
    const auto mapping_start = info.start;
    vm.apply_name(at, info.start, info.end, info.name);
    if (info.flags & 0x02) info.offset += info.start - mapping_start;
    const auto size = std::min<uint64_t>(r.rcx, sizeof(info));
    if (size && (!r.rdx || r.rdx > UINT64_MAX - (size - 1) ||
                 memory.write(r.rdx, {reinterpret_cast<const uint8_t*>(&info), size}) != cpu::CopyResult::ok))
        return fault;
    return 0;
}
}
