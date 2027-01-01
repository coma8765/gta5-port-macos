#pragma once
#include "archive_bindings.hpp"

namespace archive_graphics {
// A location in the current vertex arguments, never a borrowed snapshot or
// constant payload. The caller supplies the guard's reaching raw x4 and
// unconditional read indices from the same immutable stage. Recompute before
// each use of b[slot][word..word+1], including reuse of translated source.
struct PairBinding {
    uint64_t program, table, address;
    unsigned vertices, descriptor_read, descriptor_slot, descriptor_root, descriptor_offset;
    unsigned read, root, slot, word;
    std::array<uint32_t,4> descriptor;
    bool operator==(const PairBinding&) const = default;
};

inline PairBinding bind_guarded_pair(const auto& state, std::span<const Read> reads,
        std::span<const unsigned> unconditional, unsigned reload, unsigned offset,
        const PairBinding* previous = nullptr) {
    using namespace ps5::gpu;
    auto mandatory = [&](unsigned n) {
        return n < reads.size() && std::ranges::find(unconditional,n) != unconditional.end();
    };
    if (!state.vertex_count || !state.base || !state.fixture.empty() || state.memory.empty() ||
        !mandatory(reload) || reload > INT32_MAX || offset > UINT32_MAX-7)
        throw Error{"invalid_pair_draw",reload};
    const auto& table = reads[reload];
    if (!table.raw || table.parent != -1 || table.program || table.soffset || table.bytes != 16)
        throw Error{"invalid_pair_descriptor",reload};

    // Do not resolve other requests (especially private arms) to prove
    // this pair. The raw descriptor is a self-contained mandatory root.
    const auto root = reads.subspan(reload,1);
    const auto raw = archive_graphics::bind(root,state.users,state.memory);
    const auto words = descriptor<4>({0,0},root,raw,state.users);
    const Float4Buffer view(words,words[2]);
    const Address address = view.load_address<2>(offset);
    const Address pointer = state.users[table.sgpr] | (Address(state.users[table.sgpr+1]) << 32);
    std::optional<PairBinding> result;
    for (unsigned n : unconditional) {
        if (n >= reads.size()) throw Error{"invalid_pair_draw",n};
        const auto& r = reads[n];
        if (r.raw || r.soffset || r.parent_word) continue;
        // A direct V# binds a real prefix, even when the logical read
        // starts later. An indirect request exposes only its own bytes.
        if (r.prefix()) {
            if (descriptor<4>({-1,r.sgpr},{},{},state.users) != words) continue;
        } else if (r.parent != int(reload)) continue;
        const unsigned start = r.prefix() ? 0 : r.offset;
        const Address end = Address(r.offset)+r.bytes;
        if (offset < start || Address(offset)+8 > end) continue;
        // Preserve the exact request and slot. Only the parent index
        // changes in this two-request projection of the stage.
        if (r.slot == table.slot) throw Error{"invalid_pair_slot",n};
        std::array<Read,2> selected{table,r};
        if (!r.prefix()) {
            if (n <= reload) throw Error{"invalid_pair_descriptor",n};
            selected[1].parent = 0;
        }
        const auto bound = archive_graphics::bind(selected,state.users,state.memory);
        const auto b = std::ranges::find(bound,r.slot,&Bound::slot);
        const Address delta = address - (view.address()+start);
        if (b == bound.end() || delta+8 > b->data.size())
            throw Error{"invalid_pair_slot",n};
        if (result) {
            if (result->slot != r.slot || result->word != delta/4 || result->root != r.sgpr)
                throw Error{"ambiguous_pair_binding",n};
            continue;
        }
        result = PairBinding{state.base,pointer+table.offset,address,state.vertex_count,reload,table.slot,
                             table.sgpr,table.offset,n,r.sgpr,r.slot,unsigned(delta/4),words};
    }
    if (!result) throw Error{"missing_pair_binding",reload};
    if (previous && *previous != *result) throw Error{"stale_pair_binding",reload};
    return *result;
}
}
