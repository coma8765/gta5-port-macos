#pragma once

#include "gpu/tiled.hpp"
#include <string_view>

namespace ps5::runtime::live_profile {

enum class DirectFlip { staged, synchronous, fenced };

// Fenced flips preserve the requested lag and any stricter input ordering.
constexpr DirectFlip direct_flip_mode(const gpu::TiledSurface& surface,
                                      const char* direct, const char* conflicts) {
    if ((direct && std::string_view(direct) != "1") ||
        surface.format != gpu::TiledPixelFormat::rgba8_unorm ||
        surface.width % 128 != 0 || surface.size < 16u * 1024 * 1024)
        return DirectFlip::staged;
    return conflicts && std::string_view(conflicts) != "1"
        ? DirectFlip::synchronous : DirectFlip::fenced;
}

}
