#pragma once

#include "indexed_variant.hpp"
#include "gpu/metal/ordered_runs.hpp"
#include <memory>
#include "scoped_mip.hpp"

#include <cstdint>
#include <stdexcept>
#include <span>
#include <vector>

namespace ps5::gpu {
// CB_BLEND0_CONTROL: RGB = src * src.a + dst * (1-src.a),
// A = src.a + dst.a * (1-src.a). Both destination terms vanish at A=1.
inline constexpr uint32_t indexed_source_over = 0x65010504;

// Borrowed, immutable inputs to the verified indexed shader profile. Indices
// are relative to the first supplied 40-byte vertex, not the guest V# base.
struct ScopedIndexedDraw {
    std::span<const uint32_t> indices;
    std::span<const uint8_t> vertices, matrix, controls, rgba;
    std::span<const uint8_t> coverage{};
    IndexedVariant variant = IndexedVariant::modulation;
    bool clip_space = false;
};

// The program selects the layout. Bindings must match even on a cache hit.
struct IndexedBindingLayout {
    std::size_t controls, coverage, texture;
    unsigned width, height;
};

inline IndexedBindingLayout indexed_binding_layout(IndexedVariant variant) {
    switch (variant) {
    case IndexedVariant::interpolated:
    case IndexedVariant::modulation: return {16, 0, 4, 1, 1};
    case IndexedVariant::coverage: return {32, 64, scoped_mip_bytes, 512, 512};
    case IndexedVariant::tint: return {32, 96, scoped_rect_mip_bytes, 512, 256};
    case IndexedVariant::gradient: return {32, 144, scoped_small_mip_bytes, 128, 128};
    }
    throw std::runtime_error("unsupported_indexed_variant");
}

inline void validate_indexed_bindings(const ScopedIndexedDraw& draw) {
    const auto layout = indexed_binding_layout(draw.variant);
    if (draw.matrix.size() != 64) throw std::runtime_error("invalid_indexed_matrix_binding");
    if (draw.controls.size() != layout.controls) throw std::runtime_error("invalid_indexed_controls_binding");
    if (draw.coverage.size() != layout.coverage) throw std::runtime_error("invalid_indexed_coverage_binding");
    if (draw.rgba.size() != layout.texture) throw std::runtime_error("invalid_indexed_texture_binding");
}

// Inspect only active BGRA pixels. Alpha changes and tile padding cannot
// establish color variation. A hit still needs visual inspection.
inline bool indexed_rgb_varies(std::span<const uint8_t> pixels) {
    if (pixels.size() % 4) return false;
    for (std::size_t i = 4; i < pixels.size(); i += 4)
        if (pixels[i] != pixels[0] || pixels[i+1] != pixels[1] || pixels[i+2] != pixels[2])
            return true;
    return false;
}

// Construct after any ordered feedback has updated borrowed samples.
std::unique_ptr<metal::OrderedRuns> prepare_indexed_runs(uint32_t width, uint32_t height,
                                                        std::span<const ScopedIndexedDraw> draws,
                                                        metal::InitialColor8 initial, bool require_overwrite = false);
}
