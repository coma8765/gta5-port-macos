#pragma once

#import <Metal/Metal.h>
#include "gpu/buffer_view.hpp"
#include "gpu/surface_history.hpp"
#include "gpu/raster.hpp"
#include "gpu/shader/alpha_composite.hpp"
#include "gpu/shader/filter.hpp"
#include "gpu/shader/masked.hpp"

#include <cstring>
#include <string_view>

namespace ps5::gpu {
// Keep the existing consumer boundary until independent replay establishes
// parity. A multiply and an empty channel alone cannot identify missing light.
template<class Digest>
bool is_light_pass(Word mask, Word blend, Word vertices, Address entry,
                   std::span<const Snapshot> snapshots, Digest digest) try {
    if (mask != 15 || blend != 0x61010008 || vertices != 6) return false;
    constexpr std::size_t program_bytes = 141 * sizeof(Word);
    constexpr std::string_view light_program =
        "9c213b48c62a2866f2f9b9475da3120842a84e3364a88e5c0919a0b750a10cdd";
    const auto code = find_resource_range(entry, program_bytes, snapshots);
    return !code.empty() && digest(code) == light_program;
} catch (const Error&) {
    return false;
}

struct LightMaskPass {
    TiledSurface target;
    SurfaceState before, after;
    Word target_mask, shader_mask, blend, vertices;
    Address entry;
    std::optional<SurfaceState> source;
};

enum class LightAction { normal, preserve_rgb, cover_tiles };

template<size_t N>
std::array<Word, N> light_program_words(Address entry, std::span<const Snapshot> snapshots) {
    std::array<Word, N> words;
    const auto code = resource_range(entry, N * sizeof(Word), snapshots);
    std::memcpy(words.data(), code.data(), code.size());
    return words;
}

// Follow the exact sampled version, including an optional channel-preserving
// separable filter. No decision depends on the final value of a texel.
template<class TransparentClear>
LightAction light_action(std::span<const LightMaskPass> draws, SurfaceState sampled,
                         std::span<const Snapshot> snapshots, TransparentClear transparent_clear,
                         size_t* coverage_index = nullptr) try {
    const auto producer = [&](SurfaceState state) -> const LightMaskPass* {
        if (state.writer != SurfaceWriter::draw) return nullptr;
        auto it = std::ranges::lower_bound(draws, state.offset, {}, [](const auto& d) { return d.after.offset; });
        if (it == draws.end() || it->after != state || it->target.address != state.address ||
            it->target.format != TiledPixelFormat::rgba8_unorm ||
            it->shader_mask != 15 || it->vertices != 6 || decode_blend_equations(it->blend, 0).enabled)
            return nullptr;
        return &*it;
    };
    const auto clear = [&](SurfaceState s) {
        return s.writer == SurfaceWriter::clear && transparent_clear(s);
    };
    auto assembly = producer(sampled);
    if (!assembly) return LightAction::normal;
    if (assembly->target_mask == 15 && assembly->source) {
        const auto& vertical = *assembly;
        const auto horizontal = producer(*vertical.source);
        if (!horizontal || horizontal->target_mask != 15 || !horizontal->source ||
            horizontal->after.offset >= vertical.after.offset ||
            horizontal->target.width != vertical.target.width ||
            horizontal->target.height != vertical.target.height ||
            !clear(horizontal->before) || *horizontal->source != vertical.before)
            return LightAction::normal;
        assembly = producer(vertical.before);
        if (!assembly || assembly->target != vertical.target ||
            assembly->after.offset >= horizontal->after.offset ||
            decode_filter(light_program_words<horizontal_filter_words>(horizontal->entry, snapshots)).axis()
                != FilterAxis::horizontal ||
            decode_filter(light_program_words<vertical_filter_words>(vertical.entry, snapshots)).axis()
                != FilterAxis::vertical) return LightAction::normal;
    }
    if (assembly->target_mask != 14) return LightAction::normal;
    // The decoder verifies the constant-one red export and all three alpha
    // samples. Only GBA is stored, so the previous red plane survives.
    decode_alpha_composite(light_program_words<alpha_composite_words>(assembly->entry, snapshots));
    if (clear(assembly->before)) return LightAction::preserve_rgb;

    if (assembly == draws.data()) return LightAction::normal;
    const auto& tiles = *(assembly - 1);
    if (tiles.target != assembly->target || tiles.after != assembly->before ||
        tiles.after.writer != SurfaceWriter::draw || tiles.target_mask != 15 || tiles.shader_mask != 15 ||
        !tiles.vertices || tiles.vertices % 6 || !clear(tiles.before)) return LightAction::normal;
    const auto blend = decode_blend_equations(tiles.blend, 0);
    if (!blend.enabled || blend.alpha.operation != BlendOperation::maximum ||
        blend.color != BlendEquation{BlendFactor::source_alpha, BlendFactor::one_minus_source_alpha})
        return LightAction::normal;
    const auto masked = decode_masked(light_program_words<masked_words>(tiles.entry, snapshots));
    const auto& products = masked.products();
    if (products.resource_sgpr() || products.sampler_sgpr() != 8 || products.m0_sgpr() != 12)
        return LightAction::normal;
    for (Word i = 0; i < 4; ++i) {
        const auto channel = products.rgba()[i];
        if (channel.sampled != i || channel.input.channel != i || channel.input.attribute != 0)
            return LightAction::normal;
    }
    // Destination alpha distinguishes omitted tiles from opaque black ones
    // until the assembly overwrites it. Respect even a fully black result.
    if (coverage_index) *coverage_index = assembly - draws.data();
    return LightAction::cover_tiles;
} catch (const Error&) {
    // An unsupported producer still uses the ordinary compiled pipeline.
    return LightAction::normal;
}

inline void configure_mask_coverage(MTLRenderPipelineColorAttachmentDescriptor* color) {
    color.writeMask = MTLColorWriteMaskRed;
    color.blendingEnabled = YES;
    color.sourceRGBBlendFactor = MTLBlendFactorOneMinusDestinationAlpha;
    color.destinationRGBBlendFactor = MTLBlendFactorDestinationAlpha;
    color.rgbBlendOperation = MTLBlendOperationAdd;
}
}
