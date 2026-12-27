#pragma once
#include "scoped_effect_vertex.hpp"
#include "scoped_effect_pixel.hpp"
#include "scoped_texel.hpp"
#include "scoped_write_set.hpp"
#include "../gpu/realtime_surface_write.hpp"
#include <algorithm>
#include <map>

namespace ps5::runtime::live_profile::scoped_detail {
// AnyPS5 7251c7a8 Graphics/src/State.cpp: primitive 7 is a rectangle
// list. Culling is disabled. Clip space z is in [0,w] with near/far
// clipping enabled. The supported three corners have equal W, constant
// color and a depth plane varying along Y only.
inline void raster_effect_to(const std::array<ScopedEffectVertex,3>& vertices, const EffectPixel& pixel,
        const std::map<uint32_t,uint32_t>& cx, auto&& input, gpu::TiledSurface surface,
        auto&& writable, const ScopedWriteSet* journal = nullptr) {
    auto require = [](bool valid) {
        if (!valid) throw std::runtime_error("unsupported_scoped_effect_raster");
    };
    auto reg = [&](uint32_t key) {
        require(cx.contains(key));
        return cx.at(key);
    };
    require(surface == gpu::rgba_tiles(surface.address, surface.width, surface.height) &&
            surface.size <= (64u<<20));
    require(reg(0x204) == 0x80000 && (reg(0x205) & ~3u) == 0x1000248);
    const bool blend = reg(0x1e0) == 0x65010501;
    require(blend || reg(0x1e0) == 0x20010001);
    const auto& color = vertices.front().color;
    for (unsigned i = 0; i < 3; ++i) {
        const auto& v = vertices[i];
        const float u = i == 2, t = i != 0;
        // Compare snapped edges in the same 1/256-pixel coordinate system
        // as the triangle path, not the pre-quantization floating point.
        require(std::abs(v.position[0]) <= 16 && std::abs(v.position[1]) <= 16 &&
                std::llround((1.0 + v.position[0]) * surface.width * 128) == (i == 2 ? 256ll * surface.width : 0) &&
                std::llround((1.0 - v.position[1]) * surface.height * 128) == (i ? 256ll * surface.height : 0) &&
                std::isfinite(v.position[2]) && v.position[3] == 1 && v.color == color);
        if (pixel.textured) require(v.uv[0] == u && v.uv[1] == t);
    }
    const double top = vertices[0].position[2], bottom = vertices[1].position[2];
    require(bottom == vertices[2].position[2]);
    // Keep an owning result alive when the input provider copies. The
    // chain provider instead lends the preceding draw's staged pixels.
    decltype(input(uint64_t{}, size_t{})) texture{};
    bool transparent_blend = false;
    if (pixel.textured) {
        // Identity normalized UVs and matching geometry place every sample
        // at a texel center, also for linear filtering. Swizzle is identical.
        const auto image = gpu::tiled_image_geometry(pixel.image);
        require(image.width == surface.width && image.height == surface.height &&
                image.address != surface.address);
        texture = input(image.address, image.size);
        require(texture.size() == image.size);
        transparent_blend = blend && journal && journal->is_zero_capture(image.address, texture);
    }
    // The program packs color with V_CVT_PKRTZ_F16_F32 before blending.
    // Values outside the normalized range are not supported by this path.
    auto export_channel = [&](float value) {
        require(value >= 0 && value <= 1);
        const uint16_t half = texel_half_rtz(std::bit_cast<uint32_t>(value));
        const unsigned exp = (half >> 10) & 31;
        if (!exp) return float(half & 1023) * 0x1p-24f;
        return std::bit_cast<float>(uint32_t(((exp+112)<<23) | ((half&1023u)<<13)));
    };
    std::array<float,4> factor{};
    std::array<uint8_t,4> solid{};
    for (unsigned i = 0; i < 4; ++i) {
        factor[i] = color[i] * pixel.factor[i];
        solid[i] = texel_unorm8(std::bit_cast<uint32_t>(export_channel(factor[i])));
    }
    // With validated finite factors and premultiplied ADD, transparent
    // black yields 0 + dst * 1 for every covered channel. Preserve any
    // deferred destination. Both surfaces still undergo commit checks.
    if (transparent_blend) return;
    const auto& offsets = gpu::realtime_detail::tile_offsets<4,128>();
    const auto pitch = (surface.width + 127) / 128;
    auto covered = [&](uint32_t y) {
        const double depth = top + (bottom-top) * ((y+0.5) / surface.height);
        return depth >= 0 && depth <= 1;
    };
    // Validate the texture and shader even for a fully clipped rectangle.
    // The depth plane is affine, so testing pixel-center endpoints proves
    // either complete coverage or rejection on one side of the interval.
    const double first = top + (bottom-top)*(0.5 / surface.height);
    const double last = top + (bottom-top)*((surface.height-0.5) / surface.height);
    if (std::max(first,last) < 0 || std::min(first,last) > 1) return;
    const bool clear = !blend && !pixel.textured && covered(0) && covered(surface.height-1) &&
                       solid == std::array<uint8_t,4>{};
    std::span<uint8_t> pixels = writable(clear);
    if (clear && pixels.empty()) return;
    require(pixels.size() == surface.size);
    if (!blend && !pixel.textured) {
        // A constant export is invariant under the tile permutation. Only
        // fully covered 128x128 tiles may bypass swizzled addressing.
        const std::array block{solid, solid, solid, solid};
        const bool uniform = solid[0] == solid[1] && solid[0] == solid[2] && solid[0] == solid[3];
        for (uint32_t y = 0; y < surface.height; y += 128) {
            const auto rows = std::min(128u, surface.height-y);
            std::array<bool,128> visible;
            unsigned count = 0;
            for (unsigned row = 0; row < rows; ++row) {
                visible[row] = covered(y+row);
                count += visible[row];
            }
            if (!count) continue;
            auto* dst = pixels.data() + size_t(y/128)*pitch*65536;
            for (uint32_t x = 0; x < surface.width; x += 128, dst += 65536) {
                const auto width = std::min(128u, surface.width-x);
                if (width == 128 && count == 128) {
                    if (uniform) std::memset(dst, solid[0], 65536);
                    else for (size_t i = 0; i < 65536; i += 16)
                        std::memcpy(dst+i, block.data(), 16);
                    continue;
                }
                // Four consecutive texels share one aligned 16-byte group.
                // Leave clipped rows and any tile padding untouched.
                for (unsigned row = 0; row < rows; ++row) {
                    if (!visible[row]) continue;
                    for (unsigned i = 0; i < width/4; ++i)
                        std::memcpy(dst+offsets[row][i], block.data(), 16);
                    if (width%4)
                        std::memcpy(dst+offsets[row][width/4], block.data(), 4*(width%4));
                }
            }
        }
        return;
    }
    for (uint32_t y = 0; y < surface.height; ++y) {
        if (!covered(y)) continue;
        for (uint32_t x = 0; x < surface.width; ++x) {
            const size_t offset = (size_t(y/128)*pitch + x/128)*65536 +
                                  offsets[y%128][(x%128)/4] + 4*(x%4);
            std::array<float,4> src{};
            for (unsigned i = 0; i < 4; ++i) {
                const auto sampled = pixel.textured ? texture[offset+i] / 255.f : 1.f;
                src[i] = export_channel(sampled * factor[i]);
            }
            for (unsigned i = 0; i < 4; ++i) {
                // ONE, ONE_MINUS_SRC_ALPHA with ADD on both color and alpha.
                const float dst = blend ? pixels[offset+i] / 255.f * (1-src[3]) : 0.f;
                pixels[offset+i] = texel_unorm8(std::bit_cast<uint32_t>(src[i] + dst));
            }
        }
    }
}

inline void raster_effect(const std::array<ScopedEffectVertex,3>& vertices, const EffectPixel& pixel,
        const std::map<uint32_t,uint32_t>& cx, auto&& input, gpu::TiledSurface surface,
        std::span<uint8_t> pixels) {
    if (pixels.size() != surface.size) throw std::runtime_error("unsupported_scoped_effect_raster");
    raster_effect_to(vertices, pixel, cx, input, surface, [&](bool) { return pixels; });
}
}
