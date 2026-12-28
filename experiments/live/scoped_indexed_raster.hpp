#pragma once
#include "scoped_chain_state.hpp"
#include "scoped_indexed_attachment.hpp"

namespace ps5::runtime::live_profile {
struct IndexedPassRaster {
    gpu::RasterState raster;
    uint32_t target_mask, shader_mask, export_formats, blend;
    bool clockwise, cull_back;
};

// Context registers not carried by the self-contained pass must be
// provided by a verified queue snapshot. Never infer reset from absence.
inline IndexedPassRaster indexed_pass_raster(const IndexedPassBindings& pass,
        const gpu::IndexedAttachment& target, const indexed_detail::Bank& inherited) {
    auto c = [&](uint32_t reg) {
        if (auto it = pass.cx.find(reg); it != pass.cx.end()) return it->second;
        if (auto it = inherited.find(reg); it != inherited.end()) return it->second;
        throw gpu::Error{"missing_indexed_raster_register",pass.draw,0xa000+reg,4};
    };
    auto require = [&](bool ok) {
        if (!ok) throw gpu::Error{"unsupported_indexed_raster",pass.draw};
    };
    // The reducer seeds these pairs from QueueState. A different incoming
    // scissor would need a reducer which tracks their write provenance.
    for (auto [reg,value] : initial_scissors)
        if (inherited.contains(reg)) require(inherited.at(reg) == value);
    // Single viewport, filled triangles, no depth/stencil, polygon
    // offsets, sample masking, extra clip rectangles or layer exports.
    require(indexed_detail::get(pass.uc,0x242) == 4 && c(0x2d5) == 0x02002000);
    require(!c(0) && !c(0x200) && !c(0x201) && c(0x203) == 0x10 && c(0x202) == 0xcc0010);
    require(!c(0x2f8) && c(0x30e) == UINT32_MAX && c(0x30f) == UINT32_MAX);
    const auto mode = c(0x205);
    require((mode & ~6u) == 0x240 && c(0x2f9) == 0x2d && c(0x8c) == 0xaa99aaaa);
    require(c(0x204) == 0x01080000 && c(0x206) == 0x43f && !c(0x207));
    require(!c(0xb4) && (!c(0xb5) || c(0xb5) == 0x3f800000));
    require(!c(0x80) && !c(0x8d) && c(0x83) == 0xffff && c(0x292) == 2);
    std::array<uint32_t,4> scissor{};
    auto raster = resolve_scoped_viewport(c,0,pass.index.count,target.width,target.height,scissor,require);
    return {raster,c(0x8e),c(0x8f),c(0x1c5),c(0x1e0),bool(mode&4),bool(mode&2)};
}
}
