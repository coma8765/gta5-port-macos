#pragma once

#include "gpu/shader/program_sections.hpp"
#include "gpu/buffer_view.hpp"
#include "gpu/indexed_vertex_fetch.hpp"
#include <bitset>
#include <cstring>

namespace ps5::gpu {
// Split mappings require the same operand role at capture and binding.
enum class IndexedVertexRead { buffer, matrix };

// Direct, tightly packed read buffers. Storage reads use the entire
// declared range, independent of the selected vertex attribute interval.
inline bool indexed_typed_storage(bool vertex, Word stride, Word format) {
    return (stride == 16 && format == 0x5204) ||
           (stride == 4 && (format == 0x1d22c || format == 0x39fac)) ||
           (vertex && stride == 8 && format == 0x4022c);
}

// Capture only. ShaderUserData records offsets in dwords relative to the
// current stage's user bank. Two neighboring V# words are not a pointer.
struct IndexedFetchLayout {
    Word buffers{}, attributes{};
    std::vector<Word> semantics;
    std::bitset<32> direct_buffers, direct_images, direct_samplers;
};

// AnyPS5 7251c7a8 ShaderUserData and ShaderConstants::PtrExtendedUserData.
// A sharp starting at dword 32 is the first descriptor in the extended
// table. Keep its masks independent from the actual user register bank.
// Observation of these inputs alone never grants a compiler binding.
struct IndexedCaptureLayout {
    IndexedFetchLayout direct, extended;
    Word pointer_slot{}, extended_words{};
};

inline std::optional<IndexedCaptureLayout> indexed_capture_layout(
        const Resource& header, Word reg, Word lo, Word hi) {
    using namespace program_detail;
    const bool vertex = reg == 0xc8;
    if ((!vertex && reg != 8) || !header.address || header.address % 8 ||
        header.bytes.size() < 96 || header.bytes.size() > 65536 ||
        header.address > (Address{1} << 48) - header.bytes.size() ||
        header.bytes[90] != (vertex ? 2 : 1) ||
        !relocated_program(header,reg,lo,hi,Sections::indexed)) return {};
    auto read = [&](size_t at, unsigned n) { return read_field(header,at,n); };
    if (!read(8,8)) return {};
    const auto user = read(8,8) - header.address;
    const Word extra = read(user+40,2);
    if (extra > 32 || extra % 4 || (vertex && extra) || read(user+42,2) || read(user+44,2) != 11)
        return {};
    const auto direct = read(user,8) - header.address;
    IndexedCaptureLayout result;
    auto& layout = result.direct;
    result.extended_words = extra;
    std::bitset<64> occupied;
    for (Word i = 0; i < 11; ++i) {
        const Word slot = read(direct+2*i,2);
        if (vertex && (i == 8 || i == 10)) {
            if (slot >= 31 || slot % 2 || occupied[slot]) return {};
            occupied.set(slot).set(slot+1);
            (i == 8 ? layout.buffers : layout.attributes) = slot;
        } else if (extra && i == 5) {
            if (slot >= 31 || slot % 2) return {};
            occupied.set(slot).set(slot+1);
            result.pointer_slot = slot;
        } else if (slot != 0xffff) return {};
    }
    for (unsigned kind = 0; kind < 4; ++kind) {
        const auto count = read(user+46+2*kind,2);
        if (!count) continue;
        if (kind == 1 || (vertex && kind == 2)) return {};
        const auto table = read(user+8+8*kind,8) - header.address;
        for (size_t i = 0; i < count; ++i) {
            const Word sharp = read(table+2*i,2), slot = sharp & 0x7fff;
            const bool buffer = sharp & 0x8000;
            const Word width = buffer || kind == 2 ? 4 : 8;
            if (slot % 4 || slot + width > 32 + extra || (slot < 32 && slot + width > 32) ||
                (kind == 3 && !buffer)) return {};
            for (Word j = slot; j < slot+width; ++j) {
                if (occupied[j]) return {};
                occupied.set(j);
            }
            auto& bank = slot < 32 ? layout : result.extended;
            if (kind == 2) bank.direct_samplers.set(slot % 32);
            else (buffer ? bank.direct_buffers : bank.direct_images).set(slot % 32);
        }
    }
    if (vertex) {
        const auto inputs = read(48,8) - header.address, count = read(80,4);
        if (!count || count > 32) return {};
        for (size_t i = 0; i < count; ++i) {
            if (header.bytes[inputs+4*i+3] & 6) return {};
            layout.semantics.push_back(header.bytes[inputs+4*i]);
        }
        std::ranges::sort(layout.semantics);
    }
    // No authority to read padding or undeclared pointer data.
    if ((occupied >> 32).count() != extra) return {};
    return result;
}

// Recover exactly the declared table, never an adjacent snapshot or
// a guest pointer outside the live user bank. Execution additionally
// compares these bytes with ordered journal memory at the point of use.
inline std::span<const uint8_t> indexed_extended_table(const IndexedCaptureLayout& layout,
        std::span<const Word> users, std::span<const Snapshot> memory, size_t draw) {
    if (!layout.extended_words) return {};
    const auto slot=layout.pointer_slot;
    if (slot>=31 || slot%2 || slot+2>users.size() || users.size()>32 ||
        layout.extended_words>32 || layout.extended_words%4)
        throw Error{"invalid_indexed_extended_pointer",draw};
    const auto address=Address(users[slot]) | (Address(users[slot+1])<<32);
    const size_t bytes=4*layout.extended_words;
    if (!address || address%4 || address>(Address{1}<<48)-bytes)
        throw Error{"invalid_indexed_extended_pointer",draw};
    auto table=find_resource_range(address,bytes,memory);
    if (table.empty()) throw Error{"missing_indexed_extended_table",draw,address,bytes,"resource"};
    return table;
}

// Direct-only consumers, including retained projections, must never drop
// the declared table and accept a partial layout.
inline std::optional<IndexedFetchLayout> indexed_fetch_layout(
        const Resource& header, Word reg, Word lo, Word hi) {
    auto result = indexed_capture_layout(header,reg,lo,hi);
    if (!result || result->extended_words) return {};
    return std::move(result->direct);
}

// Observe records selected by effective vertex or instance indices. Copy
// each table result immediately because a later fetch can replace its span.
inline void observe_indexed_fetch_streams(const IndexedFetchLayout& layout, Address table,
        Address attributes, std::span<const Word> indices, Word instances, auto&& fetch, auto&& stream) {
    constexpr Address limit = Address{1} << 48;
    if (!table || !attributes || table % 4 || attributes % 4 ||
        table >= limit || attributes >= limit || indices.empty() || !instances ||
        indices.size() > generic_vertex_budget / instances) return;
    const auto [lo,hi] = std::minmax_element(indices.begin(),indices.end());
    std::array<std::bitset<32>,2> seen{};
    // Preserve a consecutive selector table as one immutable range.
    // Sparse semantics must not authorize reads between selected slots.
    std::array<Word,32> selectors{};
    if (layout.semantics.size() > selectors.size()) return;
    for (size_t i = 0; i < layout.semantics.size();) {
        const auto first = i++;
        while (i < layout.semantics.size() && layout.semantics[i] == layout.semantics[i-1]+1) ++i;
        const auto size = 4*(i-first);
        const auto at = attributes+4ull*layout.semantics[first];
        if (at > limit-size) return;
        const auto raw = fetch(at,size);
        if (raw.size() != size) return;
        std::memcpy(selectors.data()+first,raw.data(),size);
    }
    for (Word attr : std::span(selectors).first(layout.semantics.size())) {
        const Word slot = attr & 31;
        const Word instance = (attr >> 26) & 1;
        if (seen[instance][slot]) continue;
        if (table+16*slot > limit-16) return;
        const auto descriptor = fetch(table+16*slot,16);
        if (descriptor.size() != 16) return;
        std::array<Word,4> d;
        std::memcpy(d.data(),descriptor.data(),16);
        const Address address = d[0] | (Address(d[1]&65535)<<32);
        const Address stride = d[1] >> 16;
        const Word first = instance ? 0 : *lo;
        Word last = instance ? instances-1 : *hi;
        if (!address || !stride || stride >= 16384 || !d[2] || d[2]*stride > limit-address) continue;
        if (last >= d[2]) {
            // A zero-offset instance fetch with OOB_SELECT=0 can read
            // only the real prefix. Never acquire padding from the guest.
            if (!indexed_instance_prefix(attr,d[3])) continue;
            last = d[2]-1;
        }
        // A skipped nonzero offset must not hide a later supported
        // zero-offset attribute using the same instance slot.
        seen[instance].set(slot);
        stream(address + first*stride, (Address(last)-first+1)*stride);
    }
}
}
