#pragma once
#include "gpu/tiled.hpp"
#include "scoped_copy_extent.hpp"

namespace ps5::runtime::live_profile {
inline constexpr size_t feedback_max_bytes = 4u << 20;

// Packet scanning has no live scalar bindings yet. Bound the launch here,
// then prove its exact extent against the two views in validate_linear_copy.
inline bool feedback_grid(uint32_t x, uint32_t y, uint32_t z) {
    return x && y && z == 1 && x <= 16384 / copy_local_threads[0] &&
           y <= 16384 / copy_local_threads[1] &&
           size_t(x) * y <= feedback_max_bytes / (4 * copy_local_threads[0] * copy_local_threads[1]);
}

// The copy replaces a complete allocation. Padded targets need a separate
// version for the untouched bytes and cannot use this dense operation.
inline void validate_feedback_image(gpu::TiledSurface surface, size_t bytes) {
    if (surface.format != gpu::TiledPixelFormat::rg16_float || !surface.address ||
        surface.address % 65536 || surface.size != bytes || bytes > feedback_max_bytes ||
        surface != gpu::color_tiles(surface.address, surface.width, surface.height, surface.format) ||
        bytes != size_t(surface.row_bytes()) * surface.height)
        throw std::runtime_error("unsupported_feedback_inputs");
}

inline gpu::TiledSurface feedback_surface(std::span<const uint32_t,8> image) {
    const auto surface = gpu::tiled_image_geometry(image, gpu::TiledFormatPolicy::compiled);
    validate_feedback_image(surface, surface.size);
    return surface;
}

// The sampled mip chain can reinterpret the physical bytes with another
// format and tile order. Only the complete, same-base producer is forwarded.
// The remaining bytes must come from the immutable submission snapshot.
inline size_t feedback_prefix(gpu::TiledSurface producer, uint64_t base, size_t bytes) {
    gpu::check_resource_range(base, bytes);
    if (!producer.size || base >= producer.address + producer.size || producer.address >= base + bytes)
        return 0;
    if (base != producer.address || producer.size > bytes)
        throw std::runtime_error("partial_feedback_sample_range");
    return producer.size;
}
}
