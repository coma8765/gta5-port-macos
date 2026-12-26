#pragma once

#include "gpu/indexed_segments.hpp"
#include <array>
#include <set>

namespace ps5::gpu {
using IndexedVisibility = std::pair<Address,uint64_t>;

// PM4 paired sample dumps use 16 counter blocks at a 16-byte stride.
// Like AnyPS5 PacketMemory.cpp::dumpSampleCounters, put the aggregate
// in the first enabled block. Only the default all-block mask is supported.
// Each freshly cleared pair measures a delta. Its zero origin is local
// to this query, never a replacement for a persistent raw hardware counter.
inline std::array<uint64_t,32> indexed_visibility_words(uint64_t samples) {
    constexpr uint64_t ready = uint64_t{1} << 63;
    if (samples >= ready) throw Error{"invalid_indexed_sample_count",0};
    std::array<uint64_t,32> words;
    words.fill(ready);
    words[1] |= samples;
    return words;
}

// Remove output storage before any shader or table can consume its prior
// contents. The submitter independently rechecks and publishes both writes.
inline std::set<Address> reserve_indexed_queries(const IndexedSegments& plan, std::vector<Snapshot>& memory) {
    std::set<Address> destinations;
    if (plan.queries.empty()) return destinations;
    if (plan.flip || plan.wait || plan.queries.size() > 256)
        throw Error{"unsupported_indexed_queries",0};
    for (const auto& q : plan.queries) {
        check_resource_range(q.address,264);
        auto claim = [&](Address address,size_t size) {
            bool found = false;
            for (const auto& r : memory) {
                if (r.address < address ? address-r.address >= r.data.size() : r.address-address >= size)
                    continue;
                if (found || r.address != address || r.data.size() != size)
                    throw Error{"invalid_indexed_query_range",q.offset,address,size};
                found = true;
            }
            if (!found || !destinations.insert(address).second)
                throw Error{"invalid_indexed_query_range",q.offset,address,size};
            plan.check_guard_write(address,size,q.offset);
        };
        claim(q.address,256);
        claim(q.address+256,8);
    }
    std::erase_if(memory,[&](const auto& r) { return destinations.contains(r.address); });
    return destinations;
}
}
