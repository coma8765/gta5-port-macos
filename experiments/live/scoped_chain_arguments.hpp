#pragma once

#include "gpu/draw_packet.hpp"
#include "gpu/submission.hpp"
#include <array>
#include <bit>
#include <cstring>
#include <vector>

namespace ps5::runtime::live_profile {

// A terminal CHAIN transfers execution to another command buffer. Its
// address is never an argument address. Only graphics SET_BASE selects
// DRAW_INDIRECT data (scoped_agc_atomic.hpp and scoped_index.hpp).
struct ChainDrawPackets {
    std::span<const uint32_t> words;
    uint64_t inherited_base{};
    gpu::DrawState inherited_indices{};
    auto begin() const { return words.begin(); }
    auto end() const { return words.end(); }
};

inline uint64_t chain_argument_base(std::span<const uint32_t> packet, auto&& require) {
    require(packet.size()==4 && packet[0]==0xc0021100 && packet[1]==1);
    const auto base=packet[2] | (uint64_t(packet[3])<<32);
    require(base && !(base&7) && base<(1ull<<48));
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
    require(p[2]==0x280 && p[3]==0x280 && p.back()==(indexed ? 0u : 2u));
    if (multi) {
        require(packet[0]==0xc0017904 && packet[1]==0x342 &&
                packet[2]==(indexed ? 0xc6000005u : 0xc6000008u) &&
                packet[13]==0xc0017904 && packet[14]==0x342 && packet[15]==0xc6000000);
        require((p[4]&~0x40000000u)==0x280 && p[5] && p[8]>=(indexed ? 20u : 16u) && !(p[8]&3));
    }
    return indexed;
}

struct ChainDrawRange {
    uint32_t first{}, count{};
    std::vector<uint32_t> ids;
};

// The packet and resource collector establish the 16/20-byte record sizes.
// Decode the fields in MTLDraw[Indexed]PrimitivesIndirectArguments order.
// Disabled SGPR locations and one instance make records independent. Keep
// every complete triple in issue order, with no changes to direct draw state.
inline ChainDrawRange chain_indirect_range(std::span<const uint32_t> packet, uint64_t base,
        auto&& input, auto&& require, const gpu::DrawState& indices = {}) {
    using W = uint32_t;
    constexpr uint64_t limit = 1ull<<48;
    const bool indexed = validate_chain_indirect(packet,require);
    const bool multi = packet.size()==16;
    const auto p = multi ? packet.subspan(3,10) : packet;
    const W size = indexed ? 20 : 16;
    W records=1, stride=size;
    require(base && !(base&7) && !(p[1]&3) && base<=limit-size-p[1]);
    if (multi) {
        stride=p[8];
        records=p[5];
        if (p[4]&0x40000000u) {
            const auto at=p[6] | (uint64_t(p[7])<<32);
            require(at && !(at&3) && at<=limit-4);
            const auto count=input(at,4);
            require(count.size()==4);
            std::memcpy(&records,count.data(),4);
            require(records<=p[5]);
            if (!records) return {};
        }
    }
    const uint64_t extent=uint64_t(records-1)*stride+size;
    const uint64_t at=base+p[1];
    require(extent<=gpu::max_submission_bytes && extent<=limit-at);
    // Even the smallest attachment consumes one 64 KiB tile per
    // primitive against the chain's 4 GiB aggregate raster budget.
    constexpr W max_vertices = 3 * (1u<<16);
    require(records<=max_vertices/3);
    const auto data=input(at,extent);
    require(data.size()==extent);
    ChainDrawRange result;
    for (W i=0;i<records;++i) {
        std::array<W,5> args{};
        std::memcpy(args.data(),data.data()+size_t(i)*stride,size);
        const auto [count,instances,first,offset,base_instance]=args;
        require(instances==1 && !base_instance && count && !(count%3) &&
                count<=max_vertices-result.count);
        if (!indexed) {
            require(!offset && gpu::generic_draw_range(count,first));
            if (records==1) return {first,count};
            for (W j=0;j<count;++j) result.ids.push_back(first+j);
        } else {
            // Same index window as DRAW_INDEX_OFFSET_2. Reuse the platform
            // capacity, element alignment and 48-bit extent checks.
            require(!(indices.type&0xc0));
            gpu::DrawPacket view;
            try {
                view=indices.decode(std::array<W,5>{0xc0033500,count,first,count,0},0);
            } catch (const gpu::Error&) {
                require(false);
            }
            const auto raw=input(view.address,view.bytes);
            require(raw.size()==view.bytes);
            const int64_t bias=std::bit_cast<int32_t>(offset);
            for (W j=0;j<count;++j) {
                W index{};
                std::memcpy(&index,raw.data()+size_t(j)*view.width,view.width);
                const auto id=bias+index;
                require(id>=0 && id<=UINT32_MAX);
                result.ids.push_back(W(id));
            }
        }
        result.count+=count;
    }
    return result;
}
}
