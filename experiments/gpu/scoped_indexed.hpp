#pragma once
#include "indexed_presentation.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace ps5::gpu {
// Borrowed, immutable inputs to the verified indexed shader profile. Indices
// are relative to the first supplied 40-byte vertex, not the guest V# base.
struct ScopedIndexedDraw {
    std::span<const uint32_t> indices;
    std::span<const uint8_t> vertices, matrix, controls, rgba;
    std::span<const uint8_t> coverage{};
};

// Inspect only active BGRA pixels. Alpha changes and tile padding cannot
// establish color variation. A hit still needs visual inspection.
inline bool indexed_rgb_varies(std::span<const uint8_t> pixels) {
    if (pixels.size() % 4) return false;
    for (std::size_t i = 4; i < pixels.size(); i += 4)
        if (pixels[i] != pixels[0] || pixels[i+1] != pixels[1] || pixels[i+2] != pixels[2])
            return true;
    return false;
}

// Synchronous UMA rendering of ordered triangle lists. The first draw must
// cover every pixel opaquely. Returns owned, tightly packed BGRA8 rows.
std::vector<uint8_t> render_scoped_indexed(uint32_t width, uint32_t height,
                                          std::span<const ScopedIndexedDraw> draws,
                                          IndexedPresentation* display = nullptr);
}
