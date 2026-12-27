#pragma once

#include "gpu/commands.hpp"
#include <array>
#include <cstring>

namespace ps5::runtime::live_profile {

// A terminal CHAIN transfers execution to another command buffer. Its
// address is never an argument address. Only graphics SET_BASE selects
// DRAW_INDIRECT data (scoped_agc_atomic.hpp and scoped_index.hpp).
struct ChainDrawPackets {
    std::span<const uint32_t> words;
    uint64_t inherited_base{};
    auto begin() const { return words.begin(); }
    auto end() const { return words.end(); }
};

inline uint64_t chain_argument_base(std::span<const uint32_t> packet, auto&& require) {
    require(packet.size()==4 && packet[0]==0xc0021100 && packet[1]==1);
    const auto base=packet[2] | (uint64_t(packet[3])<<32);
    require(base && !(base&7) && base<(1ull<<48));
    return base;
}

struct ChainDrawRange { uint32_t first, count; };

// Single non-indexed draws without user-SGPR writes. Disabled locations
// are encoded as 0x280 by draw_location. The argument record is local to
// this draw and cannot replace NUM_INSTANCES or the direct start register.
inline ChainDrawRange chain_indirect_range(std::span<const uint32_t> packet, uint64_t base,
                                          auto&& input, auto&& require) {
    require(packet.size()==5 && packet[0]==0xc0032400 && packet[2]==0x280 &&
            packet[3]==0x280 && packet[4]==2);
    std::array<uint32_t,4> args;
    require(base && !(base&7) && !(packet[1]&3) &&
            base <= (1ull<<48)-sizeof(args)-packet[1]);
    const auto data=input(base+packet[1],sizeof(args));
    require(data.size()==sizeof(args));
    std::memcpy(args.data(),data.data(),sizeof(args));
    const auto [count,instances,first,first_instance]=args;
    require(instances==1 && !first_instance && gpu::generic_draw_range(count,first) && count%3==0);
    return {first,count};
}
}
