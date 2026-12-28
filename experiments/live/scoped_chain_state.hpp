#pragma once

#include "gpu/raster.hpp"
#include "scoped_scissors.hpp"
#include <map>

namespace ps5::runtime::live_profile {
struct ChainDraw {
    gpu::RasterState raster;
    std::array<uint32_t,4> scissor;
    std::array<uint32_t,32> vertex{}, pixel{}, interpolants{};
    uint32_t vertex_count{}, pixel_count{}, input_count{};
    bool rectangle{};
    std::span<const uint32_t> ids;
};

// Resolve the register banks after all table and direct writes.
inline ChainDraw resolve_chain_draw(auto&& c, auto&& s, uint32_t topology,
        uint32_t first, uint32_t count, uint32_t width, uint32_t height, auto&& require) {
    using W = uint32_t;
    ChainDraw draw{};
    draw.rectangle = topology == 7;
    require(topology == 4 || draw.rectangle);
    // Both triangle lists and the three supplied corners of a rectangle
    // consume complete triples. Check the range before any shader fetch.
    require(gpu::generic_draw_range(count,first) && count % 3 == 0);
    auto fp = [&](W reg) -> double { return std::bit_cast<float>(c(reg)); };
    const double sx = fp(0x10f), sy = fp(0x111);
    require(fp(0x113) == 1 && fp(0x114) == 0);
    auto& [left,top,right,bottom] = draw.scissor;
    right = width;
    bottom = height;
    auto intersect = [&](W reg) {
        const auto tl = c(reg), br = c(reg+1);
        const bool screen = reg == 0xc;
        const W mask = screen ? 0xffff : 0x7fff;
        if (!screen) {
            require(!(tl & 0x8000) && !(br & 0x80008000));
            require((tl & 0x80000000) || !c(0x80));
        }
        left = std::max(left,tl & mask);
        top = std::max(top,(tl >> 16) & mask);
        right = std::min(right,br & mask);
        bottom = std::min(bottom,(br >> 16) & mask);
    };
    intersect(0xc);
    intersect(0x81);
    intersect(0x90);
    if (c(0x292) & 2) intersect(0x94);
    require(left < right && top < bottom);
    draw.raster = {fp(0x110)-sx, fp(0x112)+sy, 2*sx, -2*sy,
                   left, top, right-left, bottom-top, gpu::BlendMode::disabled, count, first};
    try {
        draw.raster.blend_equations = gpu::decode_blend_equations(c(0x1e0),0);
        gpu::validate_raster(draw.raster,width,height,0,gpu::FramePolicy::generic);
    } catch (const gpu::Error&) {
        require(false);
    }
    auto user = [&](W reg, W flags, auto& values) {
        const auto resource = s(reg);
        require((resource & ~0x3eu) == flags);
        const W n = (resource >> 1) & 31;
        for (W i = 0; i < n; ++i) values[i] = s(reg+1+i);
        return n;
    };
    draw.vertex_count = user(0x8b,0x30000,draw.vertex);
    draw.pixel_count = user(0xb,0,draw.pixel);
    draw.input_count = c(0x1b6);
    require(draw.input_count <= draw.interpolants.size());
    for (W i = 0; i < draw.input_count; ++i) draw.interpolants[i] = c(0x191+i);
    return draw;
}
}
