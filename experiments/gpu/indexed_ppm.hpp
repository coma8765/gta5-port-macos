#pragma once
#include "indexed_display.hpp"

#include <string>
#include <vector>

namespace ps5::gpu {
enum class DisplayCapture { varied_only, snapshot };

inline std::vector<uint8_t> indexed_display_ppm(const Resource& source, Word width, Word height,
                                                DisplayCapture mode) {
    if (!read_indexed_display(source,width,height) && mode == DisplayCapture::varied_only) return {};
    // Pack directly from the validated scanout without a second full BGRA image.
    const auto surface = rgba_tiles(source.address,width,height);
    const auto header = "P6\n" + std::to_string(width) + " " + std::to_string(height) + "\n255\n";
    std::vector<uint8_t> ppm;
    ppm.reserve(header.size() + size_t(width)*height*3);
    ppm.insert(ppm.end(),header.begin(),header.end());
    for (Word y=0; y<height; ++y)
        for (Word x=0; x<width; ++x) {
            const auto* bgra = source.bytes.data() + guest_surface_offset(surface,x,y);
            ppm.push_back(bgra[2]);
            ppm.push_back(bgra[1]);
            ppm.push_back(bgra[0]);
        }
    return ppm;
}
}
