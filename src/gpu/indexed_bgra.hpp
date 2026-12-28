#pragma once
#include "gpu/submission.hpp"

#include <cstring>
#include <optional>

namespace ps5::gpu {
// Single-slice, level-zero Standard64KB with BGRA selectors. The padded
// footprint is shared with R64KBX, but the texel address equation is not.
struct IndexedBgraLayout {
    BufferRange color;
    Word width, height;
    bool srgb;
};

inline std::optional<IndexedBgraLayout> indexed_bgra_layout(std::span<const Word,8> t) {
    const Address base = (Address(t[0]) << 8) | (Address(t[1] & 255) << 40);
    const Word format = t[1] & ~0xc00000ffu;
    if (!base || base % 65536 || (format != (56u<<20) && format != (130u<<20)) ||
        (t[2] & ~0x0fffcfffu) || t[3] != 0x90900f2e || t[4] || t[5] != 0x700000 || t[6] || t[7])
        return {};
    const Word width = 1 + (t[1] >> 30) + ((t[2] & 4095) << 2), height = 1 + (t[2] >> 14);
    const size_t bytes = size_t((width+127)/128)*((height+127)/128)*65536;
    if (bytes > (Address{1}<<48)-base) return {};
    return IndexedBgraLayout{{base,bytes},width,height,format == (130u<<20)};
}

// AnyPS5 7251c7a8 TextureDetile.comp, standardOffset + standard64Extra.
// Within each 128x128 block the texel bits are x0 x1 y0 y1 y2 x2 y3
// x3 ... y6 x6. The Metal view handles both the BGRA selectors and sRGB.
inline std::vector<uint8_t> unpack_indexed_bgra(const IndexedBgraLayout& view, std::span<const uint8_t> tiles) {
    if (!view.width || !view.height || view.width > 16384 || view.height > 16384 ||
        tiles.size() != view.color.bytes ||
        tiles.size() != size_t((view.width+127)/128)*((view.height+127)/128)*65536)
        throw Error{"indexed_sample_mismatch",0};
    const auto pitch = (view.width+127)/128;
    std::vector<uint8_t> pixels(size_t(view.width)*view.height*4);
    for (Word y = 0; y < view.height; ++y) {
        for (Word x = 0; x < view.width; ++x) {
            const auto block = (y/128)*pitch + x/128;
            Word texel = (x & 3) | ((y & 7) << 2);
            for (unsigned bit = 2; bit <= 6; ++bit) texel |= ((x >> bit) & 1) << (2*bit+1);
            for (unsigned bit = 3; bit <= 6; ++bit) texel |= ((y >> bit) & 1) << (2*bit);
            std::memcpy(pixels.data() + 4*(y*view.width+x),tiles.data() + block*65536 + 4*texel,4);
        }
    }
    return pixels;
}
}
