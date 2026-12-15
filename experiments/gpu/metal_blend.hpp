#pragma once
#import <Metal/Metal.h>
#include "gpu/raster.hpp"

namespace ps5::gpu {
inline void configure_blend(MTLRenderPipelineColorAttachmentDescriptor* color, BlendMode blend) {
    color.blendingEnabled = blend != BlendMode::disabled;
    color.rgbBlendOperation = MTLBlendOperationAdd;
    color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    color.sourceAlphaBlendFactor = MTLBlendFactorOne;
    const bool maximum = blend == BlendMode::max_alpha;
    color.alphaBlendOperation = maximum ? MTLBlendOperationMax : MTLBlendOperationAdd;
    color.destinationAlphaBlendFactor = maximum ? MTLBlendFactorOne : MTLBlendFactorOneMinusSourceAlpha;
}
}
