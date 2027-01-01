#pragma once
#include "scoped_chain_state.hpp"
#include "scoped_chain_raster.hpp"
#include "scoped_sample_pixel.hpp"
#include "scoped_bc3_sample.hpp"
#include "scoped_vertex_reads.hpp"
#include <vector>

namespace ps5::runtime::live_profile {
// One indexed triangle list, center interpolation of validated parameters
// and a straight-alpha MRT0 export. All loads use the protected reader.
inline void stage_chain_alpha(const std::map<uint32_t,uint32_t>& cx,
        const ChainDraw& draw, std::span<const uint8_t> vs, std::span<const uint8_t> ps,
        auto&& input, gpu::TiledSurface surface, uint64_t& remaining, auto&& writable) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_chain_alpha");
    };
    auto c = [&](uint32_t key) {
        require(cx.contains(key));
        return cx.at(key);
    };
    const auto& r = draw.raster;
    const auto barycentrics = c(0x1b3);
    const bool adjusted = draw.input_count == 4 && !draw.pixel_count &&
                          draw.interpolants[2] == 2 && draw.interpolants[3] == 3;
    require(!draw.rectangle && c(0x1e0) == 0x65010504 && c(0x204) == 0x80000 &&
            scoped_detail::chain_filled(c(0x205),false) &&
            (barycentrics == 2 || barycentrics == 0x20) &&
            c(0x1b4) == barycentrics && c(0x1c2) == 1 &&
            (draw.input_count == 2 || adjusted) && draw.interpolants[0] == 0 && draw.interpolants[1] == 1 &&
            (draw.pixel_count == 0 || draw.pixel_count == 5) && draw.vertex_count <= draw.vertex.size() &&
            gpu::generic_draw_range(r.vertex_count,r.first_vertex) &&
            r.vertex_count % 3 == 0 && draw.ids.size() == r.vertex_count);
    // The first primitive also pays for materializing a deferred image.
    // Every additional primitive costs at least one tile, even offscreen.
    constexpr uint64_t tile = 65536;
    require(surface.size >= tile && surface.size <= remaining &&
            r.vertex_count/3-1 <= (remaining-surface.size)/tile);
    const bool sampled = draw.pixel_count == 5;
    scoped_detail::Bc3Surface image{};
    if (sampled) {
        const auto offset = scoped_detail::validate_sample_pixel(ps);
        image = scoped_detail::bc3_surface(scoped_detail::read_sample_binding(
            std::span(draw.pixel).first<5>(),offset,input));
        require(image.address+image.size <= surface.address || surface.address+surface.size <= image.address);
    } else scoped_detail::validate_chain_alpha_pixel(ps,adjusted);
    // Resolve all indices before materializing a deferred destination.
    const auto user = std::span(draw.vertex).first(draw.vertex_count);
    std::vector<scoped_detail::ScopedEffectVertex> vertices(r.vertex_count);
    std::vector<scoped_detail::ColorAdjustment> adjustments(adjusted ? r.vertex_count : 0);
    const auto parameter = sampled ? scoped_detail::EffectParameter::uv : scoped_detail::EffectParameter::rgba;
    {
        scoped_detail::VertexReads reads;
        auto fetch = [&](uint64_t at,size_t bytes) { return reads.read(at,bytes,input); };
        for (uint32_t i=0; i<r.vertex_count; ++i)
            vertices[i] = scoped_detail::run_effect_lane(vs,user,i%3,fetch,draw.ids[i],parameter,
                adjusted ? &adjustments[i] : nullptr);
    }
    auto shape = [&](uint32_t i) {
        return ScopedChainTriangle{{vertices[i].position,vertices[i+1].position,vertices[i+2].position},
                                   0,draw.scissor,{r.x,r.y,r.width,r.height}};
    };
    uint64_t work = surface.size;
    for (uint32_t i=0; i<r.vertex_count; i+=3) {
        const auto triangle = shape(i);
        validate_scoped_triangle(triangle);
        if (i) {
            const auto bytes = scoped_detail::TriangleCoverage(triangle,surface).bounds().bytes;
            require(bytes <= remaining-work);
            work += bytes;
        }
    }
    // Take the immutable texture view after all vertex loads. The read
    // provider can reuse scratch storage on every call.
    decltype(input(uint64_t{},size_t{})) texture{};
    if (sampled) {
        texture = input(image.address,image.size);
        require(texture.size() == image.size);
    }
    remaining -= work;
    auto pixels = writable();
    for (uint32_t i=0; i<r.vertex_count; i+=3) {
        const auto& a = vertices[i];
        const auto& b = vertices[i+1];
        const auto& d = vertices[i+2];
        const auto triangle = shape(i);
        if (sampled) {
            scoped_detail::raster_chain_blended(triangle,surface,pixels,{a.color[3],b.color[3],d.color[3]},
                [&](auto plane) {
                    return scoped_detail::sample_bc3(image,texture,plane(a.uv[0],b.uv[0],d.uv[0]),
                                                      plane(a.uv[1],b.uv[1],d.uv[1]));
                });
        } else if (adjusted) {
            scoped_detail::raster_chain_blended(triangle,surface,pixels,{a.opacity,b.opacity,d.opacity},
                [&](auto plane) {
                    const auto& p=adjustments[i];
                    const auto& q=adjustments[i+1];
                    const auto& t=adjustments[i+2];
                    std::array<float,4> result;
                    for (unsigned j=0; j<4; ++j) {
                        const float value = scoped_detail::effect_mad(
                            plane(p.scale[j],q.scale[j],t.scale[j]),
                            plane(a.color[j],b.color[j],d.color[j]),
                            plane(p.bias[j],q.bias[j],t.bias[j]));
                        require(std::isfinite(value));
                        result[j] = std::clamp(value,0.f,1.f);
                    }
                    return result;
                });
        } else {
            scoped_detail::raster_chain_source_over(triangle,{a.color,b.color,d.color},surface,pixels,
                                                    {a.opacity,b.opacity,d.opacity});
        }
    }
}

inline void stage_chain_effect(const std::map<uint32_t,uint32_t>& cx,
        const ChainDraw& draw, std::span<const uint8_t> vs, std::span<const uint8_t> ps,
        auto&& input, gpu::TiledSurface surface, auto&& writable, const ScopedWriteSet* journal,
        const auto& chain) {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_chain_effect");
    };
    auto c = [&](uint32_t key) {
        require(cx.contains(key));
        return cx.at(key);
    };
    const auto& r = draw.raster;
    // One center barycentric pair occupies v[0:1]. The rasterizer
    // requires W=1 at every corner, so perspective and linear center
    // produce the same plane. Additional pairs would change VGPR layout.
    const auto barycentrics = c(0x1b3);
    require(gpu::generic_draw_range(r.vertex_count,r.first_vertex) && r.vertex_count % 3 == 0 &&
            draw.vertex_count <= draw.vertex.size() && draw.pixel_count == 2 &&
            (barycentrics == 2 || barycentrics == 0x20) &&
            c(0x1b4) == barycentrics && c(0x1c2) == 1);
    const auto pointer = draw.pixel[0] | (uint64_t(draw.pixel[1]) << 32);
    auto pixel = scoped_detail::decode_effect_pixel(ps,pointer,input);
    // The effect decoder consumes four channels from input zero and
    // optionally two from input one. PARAM0 exports RGBA, PARAM1 exports XY.
    require(draw.input_count && draw.interpolants[0] == 0);
    if (pixel.textured) require(draw.input_count >= 2 && draw.interpolants[1] <= 1);
    // Resolve all vertex fetches before borrowing the texture. A guest
    // load can replace the input scratch span, and an invalid later vertex
    // must fail before the first rectangle touches the destination.
    using Rectangle = std::array<scoped_detail::ScopedEffectVertex,3>;
    Rectangle single;
    std::vector<Rectangle> list;
    std::span<Rectangle> rectangles(&single,1);
    if (r.vertex_count > 3) {
        // The caller charges one tiled surface per primitive against
        // the chain raster budget before staging this draw.
        list.resize(r.vertex_count / 3);
        rectangles = list;
    }
    const auto user = std::span(draw.vertex).first(draw.vertex_count);
    require(draw.ids.empty() || draw.ids.size()==r.vertex_count);
    uint32_t cursor = 0;
    for (auto& vertices : rectangles) {
        const auto first = draw.ids.empty() ? r.first_vertex+cursor : draw.ids[cursor];
        // Multi-draw rectangle lists may repeat the same range, but
        // each triple still uses consecutive IDs in the shared decoder.
        if (!draw.ids.empty()) require(first<=UINT32_MAX-2 &&
            draw.ids[cursor+1]==first+1 && draw.ids[cursor+2]==first+2);
        for (unsigned lane = 0; lane < vertices.size(); ++lane) {
            auto& v = vertices[lane];
            v = scoped_detail::run_effect_vertex(vs,user,lane,input,first);
            if (pixel.textured && !draw.interpolants[1]) v.uv = {v.color[0],v.color[1]};
        }
        cursor += 3;
    }

    // A single decoded pixel stage references at most one immutable image.
    // Share its checked view across the list, preserving draw order for blending.
    decltype(input(uint64_t{},size_t{})) texture{};
    uint64_t address{};
    // Same single-level, pipe-aligned DCC fields as the checked 32-bpp
    // T# layout. Normalize the local descriptor only after proving that
    // both planes belong to the earlier expanded RGBA8 attachment.
    std::span<const uint8_t> expanded;
    if (pixel.textured && (pixel.image[6] || pixel.image[7])) {
        auto plain = pixel.image;
        require((plain[6] & 0xffffff) == 0x6b0000);
        const auto keys = (uint64_t(plain[7]) << 16) | (uint64_t(plain[6] >> 24) << 8);
        plain[6] = plain[7] = 0;
        const auto source = gpu::tiled_image_geometry(plain);
        expanded = chain.expanded_texture(surface,source,keys);
        require(expanded.size() == source.size);
        address = source.address;
        pixel.image = plain;
    }
    auto sample = [&](uint64_t at, size_t n) -> std::span<const uint8_t> {
        if (!expanded.empty()) {
            require(at == address && n == expanded.size());
            return expanded;
        }
        if (texture.empty()) {
            texture = input(at,n);
            address = at;
        }
        require(at == address && n == texture.size());
        return texture;
    };
    for (const auto& vertices : rectangles)
        scoped_detail::raster_chain_effect_to(vertices,pixel,cx,sample,surface,writable,journal,
            draw.scissor,{r.x,r.y,r.width,r.height});
}
}
