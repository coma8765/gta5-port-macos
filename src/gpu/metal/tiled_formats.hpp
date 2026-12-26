#pragma once

#import <Metal/Metal.h>
#include "gpu/tiled.hpp"

namespace ps5::gpu::metal {

inline MTLPixelFormat metal_tiled_format(TiledPixelFormat format) {
    switch (format) {
    case TiledPixelFormat::rgba8_unorm: return MTLPixelFormatRGBA8Unorm;
    case TiledPixelFormat::rgb10a2_unorm: return MTLPixelFormatRGB10A2Unorm;
    case TiledPixelFormat::rg16_float: return MTLPixelFormatRG16Float;
    case TiledPixelFormat::rgba16_float: return MTLPixelFormatRGBA16Float;
    case TiledPixelFormat::rgba32_float: return MTLPixelFormatRGBA32Float;
    }
    return MTLPixelFormatInvalid;
}

}
