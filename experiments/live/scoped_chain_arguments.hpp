#pragma once

#include "gpu/draw_packet.hpp"
#include "gpu/submission.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <vector>

namespace ps5::runtime::live_profile {

// A terminal CHAIN transfers execution to another command buffer. Its
// address is never an argument address. Only graphics SET_BASE selects
// DRAW_INDIRECT data (scoped_agc_atomic.hpp and scoped_index.hpp).
struct ChainDrawPackets {
    std::span<const uint32_t> words;
    uint64_t inherited_base{};
    gpu::DrawState inherited_indices{};
    std::optional<uint32_t> inherited_offset;
    bool before_compute{};
    auto begin() const { return words.begin(); }
    auto end() const { return words.end(); }
};

inline uint64_t chain_argument_base(std::span<const uint32_t> packet, auto&& require) {
    require(packet.size()==4 && packet[0]==0xc0021100 && packet[1]==1);
    const auto base=packet[2] | (uint64_t(packet[3])<<32);
    require(base && !(base&3) && base<(1ull<<48));
    return base;
}

inline bool chain_index_setup(uint32_t h) {
    return h==0xc0001300 || h==0xc0012600 || h==0xc0017a00;
}

inline void update_chain_indices(gpu::DrawState& state, std::span<const uint32_t> p, auto&& require) {
    try { require(state.update(p,0)); }
    catch (const gpu::Error&) { require(false); }
}

// scoped_index.hpp emits the multi operation as a pair of marker writes
// surrounding one ten-word packet. Neither marker is a standalone draw.
inline size_t chain_draw_length(uint32_t h) {
    switch (h) {
    case 0xc0012d00: return 3;
    case 0xc0042700: return 6;
    case 0xc0032400: case 0xc0032500: return 5;
    case 0xc0017904: return 16;
    default: return 0;
    }
}

// Validate the complete envelope before staging any releases. The
// return value selects the indexed layout for the argument reader.
inline bool validate_chain_indirect(std::span<const uint32_t> packet, auto&& require) {
    const bool multi = packet.size()==16;
    require(multi || packet.size()==5);
    const auto p = multi ? packet.subspan(3,10) : packet;
    const bool indexed = p[0]==(multi ? 0xc0083800u : 0xc0032500u);
    require(indexed || p[0]==(multi ? 0xc0082c00u : 0xc0032400u));
    // AnyPS5 7251c7a8 Pm4.cpp: zero also denotes no SGPR destination.
    auto disabled = [](uint32_t location) { return !location || location==0x280; };
    require(disabled(p[2]) && disabled(p[3]) && p.back()==(indexed ? 0u : 2u));
    if (multi) {
        require(packet[0]==0xc0017904 && packet[1]==0x342 &&
                packet[2]==(indexed ? 0xc6000005u : 0xc6000008u) &&
                packet[13]==0xc0017904 && packet[14]==0x342 && packet[15]==0xc6000000);
        require(disabled(p[4]&~0x40000000u) && p[8]>=(indexed ? 20u : 16u) && !(p[8]&3));
        if (p[4]&0x40000000u) require((p[6] || p[7]) && !(p[6]&3) && p[7]<=0xffff);
        else require(!p[6] && !p[7]);
    }
    return indexed;
}

struct ChainDrawRange {
    uint32_t first{}, count{};
    std::vector<uint32_t> ids;
    bool indexed{}; // Automatic multi-draw also synthesizes an ID list.
};

// One 64 KiB tile per triangle against the chain's 4 GiB raster budget.
inline constexpr uint32_t max_chain_vertices = 3 * (1u<<16);

inline void validate_chain_direct(std::span<const uint32_t> p, auto&& require) {
    require(p.size()==6 && p[0]==0xc0042700 && (p[2] || p[3]) && p[3]<=0xffff &&
            p[4] && p[4]<=p[1] && p[4]<=max_chain_vertices && !(p[4]%3) && !p[5]);
}

// AnyPS5 7251c7a8 Pm4.cpp ResolveDraw. DRAW_INDEX_2 carries its
// own base and capacity. Only GE_INDX_OFFSET biases the selected IDs.
inline void append_chain_indices(ChainDrawRange& result, const gpu::DrawState& indices,
        std::span<const uint32_t> packet, uint32_t offset, auto&& input, auto&& require) {
    require(!(indices.type&0xc0));
    gpu::DrawPacket view;
    try { view=indices.decode(packet,0); }
    catch (const gpu::Error&) { require(false); }
    const auto raw=input(view.address,view.bytes);
    require(raw.size()==view.bytes);
    result.indexed = true;
    for (uint32_t j=0;j<view.count;++j) {
        uint32_t index{};
        std::memcpy(&index,raw.data()+size_t(j)*view.width,view.width);
        require(index<=UINT32_MAX-offset);
        result.ids.push_back(index+offset);
    }
}

// AnyPS5 7251c7a8 Execution/include/Pm4.hpp and Driver/Draw/Draw.cpp.
// Record startVertex, vertexOffset and startInstance are SGPR payloads.
// With disabled destinations only firstIndex selects a buffer window.
// Non-indexed records each begin at the current GE_INDX_OFFSET.
inline ChainDrawRange chain_indirect_range(std::span<const uint32_t> packet, uint64_t base,
        auto&& input, auto&& require, const gpu::DrawState& indices = {}, uint32_t indx_offset = 0) {
    using W = uint32_t;
    constexpr uint64_t limit = 1ull<<48;
    const bool indexed = validate_chain_indirect(packet,require);
    const bool multi = packet.size()==16;
    const auto p = multi ? packet.subspan(3,10) : packet;
    const W size = indexed ? 20 : 16;
    W records=1, stride=size;
    require(base && !(base&3) && !(p[1]&3) && base<=limit-size-p[1]);
    if (multi) {
        stride=p[8];
        records=p[5];
        if (p[4]&0x40000000u) {
            const auto at=p[6] | (uint64_t(p[7])<<32);
            const auto count=input(at,4);
            require(count.size()==4);
            std::memcpy(&records,count.data(),4);
            records=std::min(records,p[5]);
        }
        if (!records) return {};
    }
    const uint64_t extent=uint64_t(records-1)*stride+size;
    const uint64_t at=base+p[1];
    require(extent<=gpu::max_submission_bytes && extent<=limit-at);
    require(records<=max_chain_vertices/3);
    const auto data=input(at,extent);
    require(data.size()==extent);
    ChainDrawRange result;
    for (W i=0;i<records;++i) {
        std::array<W,5> args{};
        std::memcpy(args.data(),data.data()+size_t(i)*stride,size);
        const W count=args[0], instances=args[1];
        if (!count || !instances) continue;
        require(instances==1 && !(count%3) && count<=max_chain_vertices-result.count);
        if (!indexed) {
            require(gpu::generic_draw_range(count,indx_offset));
            if (records==1) return {indx_offset,count};
            for (W j=0;j<count;++j) result.ids.push_back(indx_offset+j);
        } else {
            // Same index window as DRAW_INDEX_OFFSET_2. Reuse the platform
            // capacity, element alignment and 48-bit extent checks.
            append_chain_indices(result,indices,std::array<W,5>{0xc0033500,count,args[2],count,0},
                                 0,input,require);
        }
        result.count+=count;
    }
    return result;
}
}
