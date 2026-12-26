#pragma once

#include "gpu/buffer_view.hpp"
#include <optional>

namespace ps5::gpu {
// AnyPS5 TextureDetile.comp standardOffset and standard64Extra.
// Thin four-byte texels in 4 KiB and 64 KiB blocks share the low
// address bits x0 x1 y0 y1 y2 x2 y3 x3 y4 x4 above the byte selector.
template<Word Side>
inline std::size_t standard_texel_offset(Word width,Word x,Word y) {
    static_assert(Side==32 || Side==128);
    const auto block = std::size_t(y/Side)*((width+Side-1)/Side) + x/Side;
    Word offset = ((x & 3u) << 2) | ((y & 7u) << 4);
    for (unsigned i=0; i<(Side==32 ? 3u : 5u); ++i) offset |= ((x >> (2+i)) & 1u) << (7+2*i);
    for (unsigned i=0; i<(Side==32 ? 2u : 4u); ++i) offset |= ((y >> (3+i)) & 1u) << (8+2*i);
    return block*Side*Side*4 + offset;
}

enum class Standard256Format { rgba8, bgra8_srgb, rgb10a2_array };
struct Standard256View {
    Address address;
    Word width, height;
    std::size_t bytes;
    Standard256Format format;
};

// AnyPS5 7251c7a8 TextureFormat.cpp and TextureTiling.cpp. A single
// four-byte plane and mip, including a one-layer array view.
inline std::optional<Standard256View> standard_256_view(std::span<const Word,8> d) {
    const Address base = (Address(d[0]) << 8) | (Address(d[1] & 255) << 40);
    if (!base || (d[2] & ~0x0fffcfffu) || d[4] || d[5] != 0x700000 || d[6] || d[7]) return {};
    const Word format = d[1] & ~0xc00000ffu;
    Standard256Format kind;
    if (format == (56u << 20) && d[3] == 0x90100fac) kind = Standard256Format::rgba8;
    else if (format == (130u << 20) && d[3] == 0x90100f2e) kind = Standard256Format::bgra8_srgb;
    else if (format == (50u << 20) && d[3] == 0xd0100fac) kind = Standard256Format::rgb10a2_array;
    else return {};
    const Word width = 1 + ((d[1] >> 30) | ((d[2] & 0xfff) << 2));
    const Word height = 1 + (d[2] >> 14);
    const std::size_t bytes = std::size_t((width + 7) / 8) * ((height + 7) / 8) * 256;
    if (base > (Address{1} << 48) - bytes) return {};
    return Standard256View{base,width,height,bytes,kind};
}
}
