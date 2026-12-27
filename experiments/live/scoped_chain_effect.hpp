#pragma once
#include "scoped_chain_state.hpp"
#include "scoped_chain_raster.hpp"

namespace ps5::runtime::live_profile {
inline void stage_chain_effect(const std::map<uint32_t,uint32_t>& cx,
        const ChainDraw& draw, std::span<const uint8_t> vs, std::span<const uint8_t> ps,
        auto&& input, gpu::TiledSurface surface, auto&& writable, const ScopedWriteSet& journal) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_chain_effect");
    };
    auto c = [&](uint32_t key) {
        require(cx.contains(key));
        return cx.at(key);
    };
    // run_effect_vertex currently exposes one three-lane wave. Never
    // replay its local lane IDs for another primitive or a nonzero base.
    const auto& r = draw.raster;
    require(!r.first_vertex && r.vertex_count == 3 && draw.pixel_count == 2 &&
            c(0x1b3) == 2 && c(0x1b4) == 2 && c(0x1c2) == 1);
    const auto pointer = draw.pixel[0] | (uint64_t(draw.pixel[1]) << 32);
    const auto pixel = scoped_detail::decode_effect_pixel(ps,pointer,input);
    // The effect decoder consumes four channels from input zero and
    // optionally two from input one. PARAM0 exports RGBA, PARAM1 exports XY.
    require(draw.input_count && draw.interpolants[0] == 0);
    if (pixel.textured) require(draw.input_count >= 2 && draw.interpolants[1] <= 1);
    std::array<scoped_detail::ScopedEffectVertex,3> vertices;
    for (unsigned i = 0; i < vertices.size(); ++i) {
        auto& v = vertices[i];
        v = scoped_detail::run_effect_vertex(vs,std::span(draw.vertex).first(draw.vertex_count),i,input);
        if (pixel.textured && !draw.interpolants[1]) v.uv = {v.color[0],v.color[1]};
    }
    scoped_detail::raster_chain_effect_to(vertices,pixel,cx,input,surface,writable,&journal,
        draw.scissor,{r.x,r.y,r.width,r.height});
}
}
