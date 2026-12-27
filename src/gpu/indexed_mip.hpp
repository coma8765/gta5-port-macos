#pragma once

#include "gpu/indexed_bc7.hpp"
#include "gpu/indexed_sampled.hpp"

#include <array>
#include <bit>

namespace ps5::gpu {
// Single-layer standard tiled views. Preserve compressed blocks;
// host texture formats supply channel and sRGB interpretation.
enum class IndexedMipFormat {
    bgra8_unorm, bc5_unorm, bc7_srgb, bc1_srgb, bc3_srgb,
    bgra8_srgb, bc1_unorm, bc6h_ufloat, rgba16_float
};

struct IndexedMipLayout {
    Address address;
    size_t bytes;
    Word width, height, levels;
    IndexedMipFormat format;
    Word tile_mode;
};

inline bool indexed_mip_control(Word control) {
    // Preserve the single-level Standard256B path and the existing
    // scoped 128/512 BGRA views (including the rectangular view).
    if (control == 0x90150fac || control == 0x90500fac || control == 0x90560f2e ||
        control == 0x90500f2e || control == 0x90900fac) return true;
    const Word last = (control >> 16) & 15;
    const Word base = control & ~0xf0000u;
    if (base == 0x90500fac) return last <= 12;
    return last >= 8 && last <= 12 && (base == 0x90900fac || base == 0x9090022c ||
                                       (base == 0x90900f2e && last != 9));
}

namespace indexed_mip_detail {
// AnyPS5 7251c7a8 TextureFormat.cpp and GuestTextureResource.cpp.
// Mode 1 uses 256 B blocks, mode 5 uses 4 KiB, mode 9 uses 64 KiB.
struct View {
    IndexedMipFormat format;
    Word guest, selectors, stride;
    bool matches(Word width, Word height, Word levels, Word mode) const {
        if (format == IndexedMipFormat::rgba16_float)
            return mode == 5 && levels == 1 && width && height && width <= 4096 && height <= 4096;
        if (!std::has_single_bit(width) || !std::has_single_bit(height) ||
            std::max(width,height) > 4096) return false;
        if (width != height && !(mode == 9 && format == IndexedMipFormat::bgra8_srgb) &&
            !(mode == 5 && format == IndexedMipFormat::bc3_srgb)) return false;
        if (levels == 1)
            return (mode == 5 && (format == IndexedMipFormat::bc1_srgb ||
                                  format == IndexedMipFormat::bgra8_srgb)) ||
                   (mode == 9 && (format == IndexedMipFormat::bc3_srgb ||
                                  format == IndexedMipFormat::bc6h_ufloat));
        if (levels != Word(std::bit_width(std::max(width,height)))) return false;
        if (mode == 1) return format == IndexedMipFormat::bc1_srgb && levels == 6;
        if (mode == 5) return format == IndexedMipFormat::bc3_srgb ||
                              (format == IndexedMipFormat::bgra8_srgb && levels == 7);
        return mode == 9 && levels >= 9 && format != IndexedMipFormat::bc6h_ufloat &&
               !(stride == 4 && levels == 10);
    }
};
inline constexpr View views[] = {
    {IndexedMipFormat::rgba16_float,71,0xfac,8},
    {IndexedMipFormat::bgra8_unorm,56,0xf2e,4},
    {IndexedMipFormat::bgra8_srgb,130,0xf2e,4},
    {IndexedMipFormat::bc1_unorm,169,0xfac,8},
    {IndexedMipFormat::bc1_srgb,170,0xfac,8},
    {IndexedMipFormat::bc3_srgb,174,0xfac,16},
    {IndexedMipFormat::bc5_unorm,177,0x22c,16},
    {IndexedMipFormat::bc6h_ufloat,179,0xfac,16},
    {IndexedMipFormat::bc7_srgb,182,0xfac,16},
};

// TextureTiling.cpp GetMipTailLayout and FillTiledMipLayout. A shared
// tail exists only for multiple levels on 4 KiB or 64 KiB tiles. Larger
// levels follow smallest first, with each dimension padded independently.
struct Level {
    size_t start;
    Word columns, rows, x0, y0;
};
struct Geometry {
    Word width, height, stride;
    size_t bytes = 0;
    std::array<Level,13> mip{};

    Geometry(const View& view, Word w, Word h, Word levels, Word mode) : stride(view.stride) {
        const Word block = mode == 1 ? 8 : mode == 5 ? 32 : 128;
        width = stride == 16 ? block/2 : block;
        height = stride == 4 ? block : block/2;
        // RGBA16F uses the same eight-byte addressing as a BC1 block,
        // but each element covers a single texel.
        const bool texels = stride == 4 || view.format == IndexedMipFormat::rgba16_float;
        const Word columns = texels ? w : std::max(1u,w/4);
        const Word rows = texels ? h : std::max(1u,h/4);
        Word tail = 0;
        while (tail < levels && (mode == 1 || levels == 1 ||
               (columns>>tail) > width/2 || (rows>>tail) > height))
            ++tail;
        // Scale the 4-byte tail origins by tile dimensions for compressed blocks.
        // Sub-4x4 BC levels still occupy distinct compressed blocks.
        constexpr Word small[][2] = {{16,0},{8,16},{0,24},{0,16},{8,8},{8,0},{0,8},{0,0}};
        constexpr Word large[][2] = {{64,0},{0,64},{32,0},{0,32},{16,0},
                                     {8,16},{0,24},{0,16},{8,8}};
        for (Word i=tail; i<levels; ++i) {
            const Word j = i-tail;
            const Word x = mode == 5 ? small[j][0]*width/32 : large[j][0]*width/128;
            const Word y = mode == 5 ? small[j][1]*height/32 : large[j][1]*height/128;
            mip[i] = {0,std::max(1u,columns>>i),std::max(1u,rows>>i),x,y};
            bytes = width*height*stride;
        }
        for (Word i=tail; i-- > 0;) {
            const Word x = std::max(1u,columns>>i), y = std::max(1u,rows>>i);
            mip[i] = {bytes,x,y,0,0};
            const auto tiles = size_t((x+width-1)/width)*((y+height-1)/height);
            bytes += tiles*width*height*stride;
        }
    }
};

// TextureDetile.comp standardOffset and standard64Extra for 8-byte
// elements. Smaller tiles use the corresponding low address bits.
inline Word bc1_offset(Word x, Word y) {
    Word result = ((x & 1) << 3) | ((y & 3) << 4) | ((x & 6) << 5);
    for (Word i=2; i<6; ++i)
        result |= (((y>>i)&1) | ((x>>i)&2)) << (4+2*i);
    return result;
}
}

// Standard64KB uncompressed half4 uses the same eight-byte element
// swizzle as BC1, with texels instead of compressed blocks.
inline std::vector<uint8_t> indexed_half4_linear(Word width, Word height, std::span<const uint8_t> raw) {
    const auto pitch = (size_t(width)+127)/128;
    if (!width || !height || width>16384 || height>16384 ||
        raw.size()!=pitch*((height+63)/64)*65536)
        throw Error{"invalid_indexed_half4_layout",0};
    std::vector<uint8_t> bytes(size_t(width)*height*8);
    for (Word y=0; y<height; ++y)
        for (Word x=0; x<width; ++x) {
            const auto offset = (pitch*(y/64)+x/128)*65536 +
                indexed_mip_detail::bc1_offset(x%128,y%64);
            std::memcpy(bytes.data()+(size_t(y)*width+x)*8,raw.data()+offset,8);
        }
    return bytes;
}

inline IndexedMipLayout indexed_mip_layout(std::span<const Word> d) {
    if (d.size() != 8 || !indexed_mip_control(d[3]) || (d[2] & ~0x0fffcfffu) || d[4] || d[6] || d[7])
        throw Error{"unsupported_indexed_mip",0};
    const Word width = 1 + (d[1] >> 30) + ((d[2] & 4095) << 2);
    const Word height = 1 + (d[2] >> 14);
    const Word levels = ((d[3]>>16)&15) + 1, mode = (d[3]>>20)&31;
    for (const auto& view : indexed_mip_detail::views) {
        if ((d[3]&4095) != view.selectors || (d[1] & ~0xc00000ffu) != (view.guest << 20) ||
            d[5] != (0x700000u | ((levels-1)<<4)) ||
            !view.matches(width,height,levels,mode)) continue;
        const Address base = (Address(d[0]) << 8) | (Address(d[1]&255) << 40);
        // Standard4KB uses unmodified block addresses, including bits 12..15.
        const size_t alignment = mode == 5 ? 4096 : 65536;
        if (!base || base % alignment)
            throw Error{"invalid_indexed_mip_base",0,base,0,"resource"};
        const size_t bytes = indexed_mip_detail::Geometry(view,width,height,levels,mode).bytes;
        check_resource_range(base,bytes);
        return {base,bytes,width,height,levels,view.format,mode};
    }
    throw Error{"unsupported_indexed_mip",0};
}

inline std::vector<uint8_t> indexed_mip_level(const IndexedMipLayout& layout,
                                              std::span<const uint8_t> raw, Word level) {
    for (const auto& view : indexed_mip_detail::views) {
        if (layout.format != view.format || level >= layout.levels ||
            !view.matches(layout.width,layout.height,layout.levels,layout.tile_mode)) continue;
        const indexed_mip_detail::Geometry g(view,layout.width,layout.height,layout.levels,layout.tile_mode);
        if (layout.bytes != g.bytes || raw.size() != g.bytes) break;
        const auto [start,columns,rows,x0,y0] = g.mip[level];
        std::vector<uint8_t> linear(size_t(columns)*rows*g.stride);
        const Word pitch = (columns+g.width-1)/g.width;
        for (Word y=0; y<rows; ++y) for (Word x=0; x<columns; ++x) {
            const auto tile = (y/g.height)*pitch + x/g.width;
            const Word tx = x0 + x%g.width, ty = y0 + y%g.height;
            const auto offset = start + tile*g.width*g.height*g.stride +
                (g.stride == 4 ? standard_texel_offset<128>(128,tx,ty) :
                 g.stride == 8 ? indexed_mip_detail::bc1_offset(tx,ty) : standard_bc16_offset(tx,ty));
            if (offset+g.stride > raw.size()) throw Error{"invalid_indexed_mip_level",level};
            std::memcpy(linear.data()+(size_t(y)*columns+x)*g.stride,raw.data()+offset,g.stride);
        }
        return linear;
    }
    throw Error{"invalid_indexed_mip_level",level};
}
}
