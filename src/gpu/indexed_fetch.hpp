#pragma once

#include "gpu/commands.hpp"
#include "gpu/indexed_user_data.hpp"
#include <algorithm>
#include <cstring>

namespace ps5::gpu {
// AnyPS5 7251c7a8 ShaderInputState.cpp DecodeVertexStageInfo. These are
// declared user-bank offsets, independent of the shader's first SGPR.
struct IndexedFetchLayout {
    Word buffers, attributes;
    std::vector<uint8_t> semantics;
};

// Called only on a relocated, registered primitive image. Keep the compact
// layout by value because subsequent snapshot reads may coalesce its storage.
inline std::optional<IndexedFetchLayout> indexed_fetch_layout(Address address, std::span<const uint8_t> h,
                                                              bool automatic = false) {
    constexpr Address limit = Address{1} << 48;
    if (!address || address % 8 || h.size() < 96 || h.size() > 65536 ||
        address > limit - h.size() || h[90] != 2) return {};
    auto read = [&](size_t at, unsigned bytes) {
        Address value = 0;
        for (unsigned i = 0; i < bytes; ++i) value |= Address(h[at+i]) << (8*i);
        return value;
    };
    auto inside = [&](Address at, Address bytes, Word alignment) {
        return at >= 96 && at <= h.size() && bytes <= h.size() - at && !(at % alignment);
    };
    const auto user = read(8,8) - address;
    const auto inputs = read(48,8) - address;
    const auto count = read(80,4);
    if (!count && !automatic) {
        const auto layout = indexed_vertex_layout(address,h);
        if (layout && layout->procedural) return IndexedFetchLayout{0xffff,0xffff,{}};
    }
    if (!inside(user,56,8) || !count || count > 32 || !inside(inputs,count*4,4) ||
        read(user+44,2) != 11) return {};
    const auto direct = read(user,8) - address;
    if (!inside(direct,22,2)) return {};
    IndexedFetchLayout result{Word(read(direct+16,2)),Word(read(direct+20,2)),{}};
    // DecodeVertexStageInfo returns no fixed-function attributes when
    // PtrVertexAttribDescTable is absent. For automatic draws recognize
    // the fully unbound direct table only. The caller still has to check
    // that the compiled shader requests no vertex attributes.
    if (automatic && std::ranges::all_of(h.subspan(direct,22), [](uint8_t v) { return v == 0xff; }))
        return result;
    if (result.buffers >= 31 || result.attributes >= 31) return {};
    for (size_t i = 0; i < count; ++i) {
        if (h[inputs+4*i+3] & 6) return {}; // Static table or attribute.
        result.semantics.push_back(h[inputs+4*i]);
    }
    return result;
}

// AnyPS5 7251c7a8 VertexInput.hpp VertexBufferReadSize and Draw.cpp
// CopyZeroPaddedDrawInput. For OOB_SELECT=0, a strided instance binding
// can extend past NUM_RECORDS. Capture only the real prefix. Restrict
// padding to nonempty, zero-offset records with no widened fetch.
inline constexpr Word indexed_instance_records(Word instances, Word records, Word control, Word offset) {
    if (instances <= records) return instances;
    return !offset && ((control >> 28) & 3) == 0 ? records : 0;
}

// AnyPS5 7251c7a8 VertexInput.hpp::VertexFetchUsesZeroBuffer.
// Limit to non-instanced float2/float4 with OOB_SELECT=0. No
// guest vertex bytes are addressed, even for a large encoded stride.
inline constexpr bool indexed_zero_fetch(Word attr, Address base, Word stride, Word count, Word control) {
    const Word format = (attr >> 5) & 511;
    const Word offset = (attr >> 14) & 4095;
    const bool float4 = format ? format == ((77u << 2) | 3) : control == 0x4dfac;
    const bool float2 = format ? format == ((64u << 2) | 1) : control == 0x4022c;
    return !count && base && !(base % 4) && !(offset % 4) && base < (Address{1} << 48) - offset &&
           stride < 16384 && !(stride % 4) && !(attr >> 26) && !(control & ~0x7ffffu) &&
           (float4 || float2) && offset + (float4 ? 16u : 8u) <= stride;
}

// Snapshot observation only. A V# proves the byte interval to inspect,
// while the shader consumer must still validate attribute formats and use.
// Keep table reads separate from the selected read-only payload. Their
// ownership requirements can differ in a mapped guest address space.
template<class Fetch, class Stream>
bool observe_indexed_fetch_streams(const IndexedFetchLayout& layout, std::span<const Word> users,
                                   std::span<const Word> indices, Fetch&& fetch, Stream&& stream, Word instances) {
    if (!instances || indices.empty() || indices.size() > generic_vertex_budget / instances ||
        users.size() > 32 || layout.semantics.empty() || layout.semantics.size() > 32 ||
        size_t(layout.buffers)+1 >= users.size() || size_t(layout.attributes)+1 >= users.size())
        return false;
    const auto pointer = [&](Word i) { return users[i] | (Address(users[i+1]) << 32); };
    const auto table = pointer(layout.buffers), attributes = pointer(layout.attributes);
    constexpr Address limit = Address{1} << 48;
    if (!table || !attributes || table % 4 || attributes % 4 || table >= limit || attributes >= limit)
        return false;
    const auto [first,last] = std::minmax_element(indices.begin(), indices.end());
    std::array<Word,2> seen{};
    for (auto semantic : layout.semantics) {
        const Address at = attributes + 4u * semantic;
        if (at > limit - 4) return false;
        const auto attribute = fetch(at, 4);
        if (attribute.size() != 4) return false;
        Word attr;
        std::memcpy(&attr,attribute.data(),sizeof(attr));
        const Word slot = attr & 31;
        // The draw consumer separately proves the instance
        // count and zero base. A slot may serve both indexing modes.
        const auto instance = (attr >> 26) & 1u;
        if (seen[instance] & (1u << slot)) continue;
        seen[instance] |= 1u << slot;
        const Address descriptor = table + slot * 16;
        if (descriptor > limit - 16) return false;
        const auto bytes = fetch(descriptor, 16);
        if (bytes.size() != 16) return false;
        std::array<Word,4> d;
        std::memcpy(d.data(), bytes.data(), 16);
        const Address base = d[0] | (Address(d[1] & 65535) << 32);
        const Address stride = d[1] >> 16;
        if (indexed_zero_fetch(attr,base,stride,d[2],d[3])) continue;
        const auto records = indexed_instance_records(instances,d[2],d[3],(attr >> 14) & 4095);
        if (instance && !records) return false;
        const Word lo = instance ? 0 : *first, hi = instance ? records - 1 : *last;
        if (!base || !stride || stride >= 16384 || hi >= d[2] || d[2]*stride > limit-base)
            return false;
        const auto n = (Address(hi)-lo+1)*stride;
        if (stream(base + stride * lo, n).size() != n) return false;
    }
    return true;
}

template<class Fetch>
bool observe_indexed_fetch(const IndexedFetchLayout& layout, std::span<const Word> users,
                           std::span<const Word> indices, Fetch&& fetch, Word instances = 1) {
    return observe_indexed_fetch_streams(layout,users,indices,fetch,fetch,instances);
}
}
