#pragma once
#include "services/scoped_map.hpp"
#include "services/scoped_vm.hpp"

namespace ps5::runtime::live_profile {
// Only for the exact float4 extent of a direct vertex V#. The mapping
// table forbids overlap and may be in any order. A reservation alone
// confers neither CPU snapshot access nor GPU read permission.
inline const char* vertex_matrix_error(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedVm* vm, uint64_t address) {
    constexpr size_t bytes = 64;
    constexpr auto end = 1ull << 48;
    if (!address || address % 4 || address >= end || bytes > end-address)
        return "invalid_indexed_vertex_buffer";
    if (!mappings.covers_virtual(address,bytes)) return "unmapped_indexed_vertex_buffer";
    if (!vm || !vm->contains(address,bytes))
        return "unreserved_indexed_vertex_buffer";
    for (const auto& m : mappings.query_mappings()) {
        const auto lo = std::max(address,m.address), hi = std::min(address+bytes,m.address+m.size);
        if (lo >= hi) continue;
        if (m.flags == services::ScopedMap::prt_flag || !(m.protection & 0x10) || !engine.gpu_readable(lo,hi-lo))
            return "denied_indexed_vertex_buffer";
        if (!(m.protection & 3)) return "unreadable_indexed_vertex_buffer";
    }
    return nullptr;
}
}
