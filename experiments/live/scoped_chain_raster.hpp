#pragma once

#include "scoped_effect_raster.hpp"

namespace ps5::runtime::live_profile::scoped_detail {

// AnyPS5 7251c7a8 Graphics/src/State.cpp decodePolygonMode. POLY_MODE
// zero fills regardless of the type fields. KEEP_TOGETHER only affects
// scheduling. Winding is immaterial without culling, and rects ignore cull.
inline bool chain_filled(uint32_t raster, bool rectangle) {
    if ((raster & ~0x010007ffu) || (!rectangle && (raster & 3))) return false;
    return !(raster & 0x18) || (raster & 0x7f8) == 0x248;
}

// The effect decoder accepts normalized linear sampling with wrap on X/Y.
// Resolve the four taps independently, including across tile and image edges.
inline std::array<float,4> chain_sample(gpu::TiledSurface image, std::span<const uint8_t> data,
                                        double u, double v) {
    struct Taps { uint32_t a, b; double weight; };
    auto taps = [](double coord, uint32_t size) {
        const double p = (coord - std::floor(coord)) * size - 0.5;
        const auto a = uint32_t(int(std::floor(p)) + int(size)) % size;
        return Taps{a, (a+1)%size, p-std::floor(p)};
    };
    const auto x = taps(u,image.width), y = taps(v,image.height);
    const auto a = gpu::guest_surface_offset(image,x.a,y.a), b = gpu::guest_surface_offset(image,x.b,y.a);
    const auto c = gpu::guest_surface_offset(image,x.a,y.b), d = gpu::guest_surface_offset(image,x.b,y.b);
    std::array<float,4> result;
    for (unsigned i=0; i<4; ++i) {
        const double top = std::lerp(double(data[a+i]),double(data[b+i]),x.weight);
        const double bottom = std::lerp(double(data[c+i]),double(data[d+i]),x.weight);
        result[i] = float(std::lerp(top,bottom,y.weight)/255.);
    }
    return result;
}

inline void raster_chain_effect_to(const std::array<ScopedEffectVertex,3>& vertices, const EffectPixel& pixel,
        const std::map<uint32_t,uint32_t>& cx, auto&& input, gpu::TiledSurface surface,
        auto&& writable, const ScopedWriteSet* journal, std::array<uint32_t,4> scissor,
        std::array<double,4> viewport) {
    auto require = [](bool valid) {
        if (!valid) throw std::runtime_error("unsupported_scoped_effect_raster");
    };
    require(surface == gpu::rgba_tiles(surface.address,surface.width,surface.height) &&
            surface.size <= (64u<<20));
    auto reg = [&](uint32_t key) {
        require(cx.contains(key));
        return cx.at(key);
    };
    require(reg(0x204) == 0x80000 && chain_filled(reg(0x205),true));
    const bool blend = reg(0x1e0) == 0x65010501;
    require(blend || !(reg(0x1e0) & 0xc000e000u));
    gpu::TiledSurface image{};
    if (pixel.textured) {
        image = gpu::tiled_image_geometry(pixel.image);
        require(image.address + image.size <= surface.address || surface.address + surface.size <= image.address);
    }

    // Snap to the same 1/256 pixel grid as triangle coverage. Equal W
    // makes all interpolants affine over the inferred fourth corner.
    std::array<int64_t,3> x,y;
    const auto& [ox,oy,w,h] = viewport;
    // The existing tile helper also checks these precise encodings.
    // Other equivalent states take the general raster path.
    bool direct = (reg(0x205) & ~3u) == 0x1000248 && (blend || reg(0x1e0) == 0x20010001) &&
                  !ox && !oy && w == surface.width && h == surface.height &&
                  scissor == std::array{0u,0u,surface.width,surface.height} &&
                  (!pixel.textured || (image.width == surface.width && image.height == surface.height)) &&
                  vertices[1].position[2] == vertices[2].position[2];
    for (unsigned i=0; i<3; ++i) {
        const auto& v = vertices[i];
        require(v.position[3] == 1 && std::isfinite(v.position[2]) &&
                std::abs(v.position[0]) <= 16 && std::abs(v.position[1]) <= 16);
        for (auto c : v.color) require(std::isfinite(c));
        if (pixel.textured) for (auto t : v.uv) require(std::isfinite(t));
        x[i] = std::llround(ox*256 + (1.0 + v.position[0])*w*128);
        y[i] = std::llround(oy*256 + (1.0 - v.position[1])*h*128);
        direct &= x[i] == (i==2 ? 256ll*surface.width : 0) && y[i] == (i ? 256ll*surface.height : 0) &&
                  v.color == vertices[0].color && (!pixel.textured || (v.uv[0] == (i==2) && v.uv[1] == (i!=0)));
    }
    if (direct) return raster_effect_to(vertices,pixel,cx,input,surface,writable,journal);

    decltype(input(uint64_t{},size_t{})) texture{};
    if (pixel.textured) {
        texture = input(image.address,image.size);
        require(texture.size() == image.size);
    }
    const auto [left,right] = std::minmax({x[0],x[1],x[2]});
    const auto [top,bottom] = std::minmax({y[0],y[1],y[2]});
    if (left == right || top == bottom) return;
    // Find the corner with horizontal and vertical neighbours. No ordering
    // or winding is implied by the three vertices of a rectangle list.
    unsigned origin=0, horizontal=0, vertical=0;
    for (; origin<3; ++origin) {
        horizontal = (origin+1)%3;
        vertical = (origin+2)%3;
        if (x[horizontal] == x[origin]) std::swap(horizontal,vertical);
        if (x[horizontal] != x[origin] && y[horizontal] == y[origin] &&
            x[vertical] == x[origin] && y[vertical] != y[origin]) break;
    }
    require(origin<3);
    // First sample center at or after the edge, so right/bottom are exclusive.
    auto edge = [](int64_t p) { return uint32_t(std::max<int64_t>(0,p+127)/256); };
    const auto x0 = std::max(scissor[0],edge(left)), y0 = std::max(scissor[1],edge(top));
    const auto x1 = std::min({scissor[2],edge(right),surface.width});
    const auto y1 = std::min({scissor[3],edge(bottom),surface.height});
    if (x0>=x1 || y0>=y1) return;
    std::span<uint8_t> pixels = writable(false);
    require(pixels.size() == surface.size);
    const auto& a = vertices[origin];
    const auto& b = vertices[horizontal];
    const auto& c = vertices[vertical];
    for (uint32_t row=y0; row<y1; ++row) {
        const double t = (256.*row+128-y[origin])/(y[vertical]-y[origin]);
        for (uint32_t col=x0; col<x1; ++col) {
            const double s = (256.*col+128-x[origin])/(x[horizontal]-x[origin]);
            auto plane = [&](double p, double q, double r) { return p + s*(q-p) + t*(r-p); };
            const auto z = plane(a.position[2],b.position[2],c.position[2]);
            if (z<0 || z>1) continue;
            auto factor = pixel.factor;
            if (pixel.textured) {
                const auto sample = chain_sample(image,texture,plane(a.uv[0],b.uv[0],c.uv[0]),
                                                               plane(a.uv[1],b.uv[1],c.uv[1]));
                for (unsigned i=0; i<4; ++i) factor[i] *= sample[i];
            }
            std::array<float,4> src;
            for (unsigned i=0; i<4; ++i) {
                const float value = float(plane(a.color[i],b.color[i],c.color[i])) * factor[i];
                require(value >= 0 && value <= 1);
                const auto half = texel_half_rtz(std::bit_cast<uint32_t>(value));
                const unsigned exp = half>>10;
                src[i] = exp ? std::bit_cast<float>(uint32_t(((exp+112)<<23) | ((half&1023u)<<13)))
                             : float(half)*0x1p-24f;
            }
            auto* dst = pixels.data()+gpu::guest_surface_offset(surface,col,row);
            for (unsigned i=0; i<4; ++i) {
                const float retained = blend ? dst[i]/255.f*(1-src[3]) : 0.f;
                dst[i] = texel_unorm8(std::bit_cast<uint32_t>(src[i]+retained));
            }
        }
    }
}
}
