#pragma once

#include "gpu/buffer_view.hpp"
#include "gpu/indexed_depth.hpp"

namespace ps5::gpu {
// AnyPS5 7251c7a8 TextureFormat.cpp and TextureTiling.cpp. One R16_UNORM
// array layer, level zero, SW_64KB_Z_X, zero pipe/bank XOR, no metadata.
// This uses the same mode-24 equation as D16 but exposes raw UNORM bits.
class IndexedZ16 {
    friend IndexedZ16 indexed_z16(std::span<const Word,8>);

    IndexedZ16(Address base, Word w, Word h)
        : address(base), bytes(std::size_t((w+255)/256)*((h+127)/128)*65536),
          width(w), height(h) {
        if (!base || base%65536)
            throw Error{"invalid_indexed_z16_address",0,address,bytes,"resource"};
        check_resource_range(address,bytes);
    }

public:
    const Address address;
    const std::size_t bytes;
    const Word width, height;

    std::vector<uint8_t> linear(std::span<const uint8_t> raw) const {
        if (raw.size() != bytes)
            throw Error{"invalid_indexed_z16_extent",0,address,bytes,"resource"};
        std::vector<uint8_t> out(std::size_t(width)*height*2);
        for (Word y=0; y<height; ++y)
            for (Word x=0; x<width; ++x)
                std::memcpy(out.data()+(std::size_t(y)*width+x)*2,
                            raw.data()+indexed_depth_offset(width,2,x,y),2);
        return out;
    }
};

inline IndexedZ16 indexed_z16(std::span<const Word,8> d) {
    if ((d[1]&~0xc00000ffu) != (7u<<20) || (d[2]&~0x0fffcfffu) ||
        d[3] != 0xd1800204 || d[4] || d[5] != 0x700000 || d[6] || d[7])
        throw Error{"unsupported_indexed_z16",0};
    return {(Address(d[0])<<8) | (Address(d[1]&255)<<40),
            1 + (d[1]>>30) + ((d[2]&4095)<<2),1 + (d[2]>>14)};
}
}
