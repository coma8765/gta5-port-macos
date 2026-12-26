#pragma once

#include "gpu/indexed_bc7.hpp"
#include "gpu/indexed_sampled.hpp"

namespace ps5::gpu {
// Single-layer square standard tiled views. Preserve compressed blocks;
// host texture formats supply channel and sRGB interpretation.
enum class IndexedMipFormat { bgra8_unorm, bc5_unorm, bc7_srgb, bc1_srgb, bc3_srgb };

struct IndexedMipLayout {
    Address address;
    size_t bytes;
    Word width, height, levels;
    IndexedMipFormat format;
};

namespace indexed_mip_detail {
struct View {
    Word control, guest_format, width;
    IndexedMipFormat format;
    Word levels() const { return ((control >> 16) & 15) + 1; }
};
// AnyPS5 7251c7a8 TextureFormat.cpp and GuestTextureResource.cpp.
// Tile mode 5 uses 4 KiB blocks; mode 9 uses 64 KiB blocks.
inline constexpr View views[] = {
    {0x90980f2e, 56, 256, IndexedMipFormat::bgra8_unorm},
    {0x9098022c,177, 256, IndexedMipFormat::bc5_unorm},
    {0x909b0fac,182,2048, IndexedMipFormat::bc7_srgb},
    {0x90500fac,170, 128, IndexedMipFormat::bc1_srgb},
    {0x909c022c,177,4096, IndexedMipFormat::bc5_unorm},
    {0x90900fac,174,4096, IndexedMipFormat::bc3_srgb},
    {0x909c0fac,170,4096, IndexedMipFormat::bc1_srgb},
};

// TextureTiling.cpp GetMipTailLayout and FillTiledMipLayout. A shared
// tail exists only for multiple levels. Larger levels follow smallest first.
struct Level {
    size_t start;
    Word side, x0, y0;
};
struct Geometry {
    Word width, height, stride;
    size_t bytes = 0;
    std::array<Level,13> mip{};

    explicit Geometry(const View& view) {
        const bool bgra = view.format == IndexedMipFormat::bgra8_unorm;
        const bool bc1 = view.format == IndexedMipFormat::bc1_srgb;
        const bool small = view.control == 0x90500fac;
        width = small ? 32 : bgra || bc1 ? 128 : 64;
        height = small ? 16 : bgra ? 128 : 64;
        stride = bgra ? 4 : bc1 ? 8 : 16;
        const Word full = bgra ? view.width : view.width/4;
        Word tail = 0;
        while (tail < view.levels() && (view.levels() == 1 || (full>>tail) > width/2))
            ++tail;
        // kMipTailThin64KB. Even sub-4x4 BC levels occupy a complete
        // compressed block at a distinct position in the tail.
        constexpr Word positions[][2] = {{64,0},{0,64},{32,0},{0,32},{16,0},
                                         {8,16},{0,24},{0,16},{8,8}};
        for (Word i=tail; i<view.levels(); ++i) {
            mip[i] = {0,std::max(1u,full>>i),positions[i-tail][0]*width/128,
                      positions[i-tail][1]*height/128};
            bytes = 65536;
        }
        for (Word i=tail; i-- > 0;) {
            const Word side = full >> i;
            mip[i] = {bytes,side,0,0};
            // Every admitted non-tail level consists of whole tiles.
            bytes += size_t(side)*side*stride;
        }
    }
};

// TextureDetile.comp standardOffset and standard64Extra for 8-byte
// elements. A 32x16 Standard4KB tile uses only the low twelve bits.
inline Word bc1_offset(Word x, Word y) {
    Word result = ((x & 1) << 3) | ((y & 3) << 4) | ((x & 6) << 5);
    for (Word i=2; i<6; ++i)
        result |= (((y>>i)&1) | ((x>>i)&2)) << (4+2*i);
    return result;
}
}

inline bool indexed_mip_control(Word control) {
    for (const auto& view : indexed_mip_detail::views)
        if (control == view.control) return true;
    return false;
}

inline IndexedMipLayout indexed_mip_layout(std::span<const Word> d) {
    if (d.size() != 8 || (d[2] & ~0x0fffcfffu) || d[4] || d[6] || d[7])
        throw Error{"unsupported_indexed_mip",0};
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    for (const auto& view : indexed_mip_detail::views) {
        if (d[3] != view.control || (d[1] & ~0xc00000ffu) != (view.guest_format << 20) ||
            width != height || width != view.width || d[5] != (0x700000u | ((view.levels()-1)<<4)))
            continue;
        const Address base = (Address(d[0]) << 8) | (Address(d[1]&255) << 40);
        if (!base || base % 65536)
            throw Error{"invalid_indexed_mip_base",0,base,0,"resource"};
        const size_t bytes = indexed_mip_detail::Geometry(view).bytes;
        check_resource_range(base,bytes);
        return {base,bytes,width,height,view.levels(),view.format};
    }
    throw Error{"unsupported_indexed_mip",0};
}

inline std::vector<uint8_t> indexed_mip_level(const IndexedMipLayout& layout,
                                              std::span<const uint8_t> raw, Word level) {
    for (const auto& view : indexed_mip_detail::views) {
        if (layout.format != view.format || layout.width != view.width || layout.height != view.width ||
            layout.levels != view.levels() || level >= view.levels()) continue;
        const indexed_mip_detail::Geometry g(view);
        if (layout.bytes != g.bytes || raw.size() != g.bytes) break;
        const auto [start,side,x0,y0] = g.mip[level];
        std::vector<uint8_t> linear(size_t(side)*side*g.stride);
        for (Word y=0; y<side; ++y) for (Word x=0; x<side; ++x) {
            const auto tile = (y/g.height)*(side/g.width) + x/g.width;
            const Word tx = x0 + x%g.width, ty = y0 + y%g.height;
            const auto offset = start + tile*g.width*g.height*g.stride +
                (g.stride == 4 ? standard_texel_offset<128>(128,tx,ty) :
                 g.stride == 8 ? indexed_mip_detail::bc1_offset(tx,ty) : standard_bc16_offset(tx,ty));
            if (offset+g.stride > raw.size()) throw Error{"invalid_indexed_mip_level",level};
            std::memcpy(linear.data()+(size_t(y)*side+x)*g.stride,raw.data()+offset,g.stride);
        }
        return linear;
    }
    throw Error{"invalid_indexed_mip_level",level};
}
}
