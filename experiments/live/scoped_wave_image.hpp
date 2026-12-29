#pragma once
#include "gpu/guest_surface_write.hpp"
#include "scoped_texel.hpp"

#include <algorithm>
#include <bit>

namespace ps5::runtime::live_profile {

// Single-level, uncompressed GFX10 images. The caller supplies a validated
// snapshot of the allocation and journals the whole modified image.
class ScopedWaveImage {
    using W = uint32_t;
    W width, height, depth, format, selectors, mask, tile, pixel, pipe_xor{};
    bool store;
    size_t pitch{}, slice{};

    static void require(bool condition) {
        if (!condition) throw std::runtime_error("unsupported_scoped_wave_image");
    }

    // AnyPS5 7251c7a8 TextureSwizzleEquations.hpp and TextureDetile.comp.
    // A thick 64 KiB block spans sixteen slices. Both absolute coordinates
    // and the layer number feed the XOR terms, including across blocks.
    size_t thick_offset(W x, W y, W z) const {
        using Equation = std::array<W,16>;
        constexpr Equation s4{0,0,1,0x1000,0x1000000,0x2000,2,0x2000000,
             0x20004020,0x10020004,0x04010010,0x08008008,8,0x08000000,0x10000,16};
        constexpr Equation s8{0,0,0,1,0x1000000,0x1000,2,0x2000000,
             0x20002020,0x10010004,0x04008010,0x08004008,8,0x08000000,0x8000,16};
        constexpr Equation d4{0,0,1,0x1000,2,0x1000000,0x2000,0x2000000,
             0x8008,0x10010,0x04020040,0x44020,4,0x08000000,0x8000,16};
        constexpr Equation d8{0,0,0,1,0x1000,0x1000000,2,0x2000000,
             0x8008,0x10010,0x04020040,0x42020,4,0x08000000,0x4000,8};
        const auto& eq = tile == 0x19 ? (pixel == 4 ? s4 : s8) : (pixel == 4 ? d4 : d8);
        const W xyz = (x & 4095) | ((y & 4095) << 12) | (z << 24);
        W within = pipe_xor;
        for (unsigned i = 0; i < 16; ++i)
            within ^= W(std::popcount(xyz & eq[i]) & 1) << i;
        return (z/16)*slice + (y/(128/pixel))*pitch + (x/32)*65536 + within;
    }

    // SW_4KB_S, TextureSwizzleEquations.hpp equation 0x105. Within
    // each block the low three coordinate bits interleave X,Z,Y.
    // Four-byte elements put X0,Y0 below Z0 and shift the Y stream up
    // one coordinate bit. This mode has no pipe/bank XOR field.
    size_t standard4k_offset(W x, W y, W z) const {
        auto spread = [](W a) { return (a&1) | ((a&2)<<2) | ((a&4)<<4); };
        const W xy = pixel == 8 ? (spread(x)<<3) | (spread(y)<<5)
                                : ((x&1)<<2) | ((y&1)<<3) | (spread(x&6)<<3) | (spread(y>>1)<<5);
        return (z/8)*slice + (y/(64/pixel))*pitch + (x/8)*4096 + (xy | (spread(z)<<4));
    }

    size_t offset(W x, W y, W z) const {
        if (!tile) return z*slice + y*pitch + x*pixel;
        if (tile == 5) return standard4k_offset(x,y,z);
        if (tile != 0x1b) return thick_offset(x,y,z);
        // R64KBX volumes use a stack of thin layers. Equation 27 adds
        // reversed slice bits to address bits 8..11. Eight-byte texels
        // also include the absolute Y block parity in bit 11.
        const gpu::TiledSurface surface{address,width,height,slice,
            pixel == 8 ? gpu::TiledPixelFormat::rgba16_float : gpu::TiledPixelFormat::rgba8_unorm};
        const W layer = ((z&1)<<11) | ((z&2)<<9) | ((z&4)<<7) | ((z&8)<<5);
        const W y_bit = pixel == 8 ? ((y & 64) << 5) : 0;
        return z*slice + (gpu::guest_surface_offset(surface,x,y) ^ layer ^ y_bit ^ pipe_xor);
    }

    static W from_half(W h) {
        const W sign = (h & 0x8000) << 16;
        const W exp = (h >> 10) & 31, frac = h & 1023;
        if (exp == 31) return sign | 0x7f800000 | (frac << 13) | (frac ? 0x400000 : 0);
        if (!exp) return sign | std::bit_cast<W>(float(frac)*0x1p-24f);
        return sign | ((exp+112) << 23) | (frac << 13);
    }

    static W unorm(W bits, W max) {
        if ((bits >> 31) || bits > 0x7f800000) return 0;
        if (bits >= 0x3f800000) return max;
        const W shift = 150 - (bits >> 23);
        if (shift > 40) return 0;
        const uint64_t scaled = uint64_t((bits & 0x7fffff) | 0x800000)*max;
        const uint64_t half = uint64_t{1} << (shift-1);
        return W((scaled + half-1 + ((scaled >> shift) & 1)) >> shift);
    }

    static W small_float(W bits, unsigned drop) {
        const W h = scoped_detail::texel_half_rtz(bits);
        if ((h & 0x7fff) > 0x7c00) return (0x7c00 >> drop) | std::max(1u,(h & 1023) >> drop);
        return h & 0x8000 ? 0 : h >> drop;
    }

    // TextureFormat.cpp. Dmask indexes logical channels, then DST_SEL
    // maps the logical value to the physical element component.
    W read(uint64_t raw, W i) const {
        auto normalized = [](W x, W maximum) {return std::bit_cast<W>(float(x)/float(maximum));};
        if (format == 56) return normalized((raw >> (8*i)) & 255,255);
        if (format == 50) return i == 3 ? normalized(raw >> 30,3) : normalized((raw >> (10*i)) & 1023,1023);
        if (format == 36 && i < 3) {
            const unsigned drop = i == 2 ? 5 : 4;
            return from_half(((raw >> (11*i)) << drop) & 0x7fff);
        }
        if (format == 65 || (format == 23 && i < 2)) return normalized((raw >> (16*i)) & 65535,65535);
        if (format == 71 || (format == 29 && i < 2)) return from_half((raw >> (16*i)) & 65535);
        if ((format == 64 && i < 2) || (format == 22 && !i)) return W(raw >> (32*i));
        return i == 3 ? 0x3f800000 : 0;
    }

    uint64_t pack(std::span<const W> data) const {
        std::array<W,4> v{};
        for (W i=0; i<(format == 36 ? 3u : 4u); ++i) v[((selectors >> (3*i)) & 7)-4] = data[i];
        if (format == 36)
            return small_float(v[0],4) | (small_float(v[1],4)<<11) | (small_float(v[2],5)<<22);
        if (format == 50)
            return unorm(v[0],1023) | (unorm(v[1],1023)<<10) | (unorm(v[2],1023)<<20) | (unorm(v[3],3)<<30);
        uint64_t raw = 0;
        for (W i=0; i<4; ++i) {
            if (format == 56) raw |= uint64_t(scoped_detail::texel_unorm8(v[i])) << (8*i);
            if (format == 65) raw |= uint64_t(unorm(v[i],65535)) << (16*i);
            if (format == 71) raw |= uint64_t(scoped_detail::texel_half_rtz(v[i])) << (16*i);
        }
        return raw;
    }

public:
    uint64_t address;
    size_t bytes;

    ScopedWaveImage(std::span<const W,8> d, bool writing, W dmask) : mask(dmask), store(writing) {
        static_assert(std::endian::native == std::endian::little);
        require(mask && mask <= 15 && (!store || mask == 15));
        require(!(d[1] & ~0xdff000ffu) && !(d[2] & ~0x0fffcfffu) &&
                (d[3] >> 28) == (store ? 10u : 9u) && !(d[3] & 0x0e0ff000u) &&
                d[4] <= 0x1fff && !(d[5] & ~(store ? 0x700001u : 0x700000u)) && !d[6] && !d[7]);
        address = (uint64_t(d[0])<<8) | (uint64_t(d[1] & 255)<<40);
        format = (d[1]>>20) & 511;
        selectors = d[3] & 4095;
        tile = (d[3]>>20) & 31;
        width = 1 + (d[1]>>30) + ((d[2] & 4095)<<2);
        height = 1 + (d[2]>>14);
        depth = store ? 1+d[4] : 1;
        require(format == 36 || format == 50 || format == 56 || format == 65 || format == 71 ||
                (!store && (format == 22 || format == 23 || format == 29 || format == 64)));
        pixel = format == 64 || format == 65 || format == 71 ? 8 : 4;
        if (store) require(selectors == 0xfac || selectors == 0xf2e ||
                           (format == 36 && selectors == 0x3ac));
        for (W i=0; i<4; ++i) {
            const W sel = (selectors >> (3*i)) & 7;
            require(sel != 2 && sel != 3);
        }
        if (!tile) {
            const size_t row = (store ? width : std::max(width,d[4]+1))*pixel;
            pitch = (row+255) & ~size_t{255};
            slice = pitch*height;
            bytes = slice*depth;
        } else if (tile == 5) {
            // TextureTiling.cpp ThickBlockExtent and ComputeThickLayout.
            // Blocks are 8x16x8 at 32 bpp and 8x8x8 at 64 bpp.
            require(store);
            const W bh = 64/pixel;
            pitch = size_t((width+7)/8)*4096;
            slice = pitch*((height+bh-1)/bh);
            bytes = slice*((depth+7)/8);
        } else {
            require((store || !d[4]) && (tile == 0x1b || (store && (tile == 0x19 || tile == 0x1a))));
            pipe_xor = W(address & 65535);
            address -= pipe_xor;
            const bool thin = tile == 0x1b;
            const W bw = thin ? 128 : 32, bh = (thin ? 512 : 128)/pixel;
            pitch = size_t((width+bw-1)/bw)*65536;
            slice = pitch*((height+bh-1)/bh);
            bytes = slice*(thin ? depth : (depth+15)/16);
        }
        require(address && bytes <= (4u<<20) && address <= (uint64_t{1}<<48)-bytes);
    }

    size_t texel_count() const { return size_t(width)*height*depth; }

    bool in_bounds(std::span<const W> coords) const {
        require(coords.size() == (store ? 3 : 2));
        return coords[0] < width && coords[1] < height && (!store || coords[2] < depth);
    }

    // Logical index for the per-dispatch duplicate-store check.
    size_t texel_index(std::span<const W> coords) const {
        require(store && in_bounds(coords));
        return (size_t(coords[2])*height + coords[1])*width + coords[0];
    }

    void access(std::span<uint8_t> backing, std::span<const W> coords, std::span<W> data,
                std::span<uint64_t> written = {}) const {
        require(backing.size() == bytes && data.size() == size_t(std::popcount(mask)));
        if (!in_bounds(coords)) {
            if (!store) std::ranges::fill(data,0);
            return;
        }
        const auto at = offset(coords[0],coords[1],store ? coords[2] : 0);
        require(at <= bytes-pixel);
        if (store) {
            // Track actual physical dwords, including stores that happen
            // to leave a texel unchanged. Padding is never marked.
            if (!written.empty()) {
                require(!(at % pixel) && at / 256 < written.size());
                written[at / 256] |= uint64_t(pixel == 8 ? 3 : 1) << ((at / 4) % 64);
            }
            const auto raw = pack(data);
            std::memcpy(backing.data()+at,&raw,pixel);
        } else {
            uint64_t raw = 0;
            std::memcpy(&raw,backing.data()+at,pixel);
            unsigned lane = 0;
            for (W i=0; i<4; ++i) if (mask & (1u<<i)) {
                const W sel = (selectors >> (3*i)) & 7;
                data[lane++] = sel == 0 ? 0 : sel == 1 ? 0x3f800000 : read(raw,sel-4);
            }
        }
    }
};
}
