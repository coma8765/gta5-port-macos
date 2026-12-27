#pragma once
#import <Metal/Metal.h>
#include "gpu/raster.hpp"

namespace ps5::gpu {
inline void configure_blend(MTLRenderPipelineColorAttachmentDescriptor* color,
                            const BlendEquations& blend) {
    constexpr MTLBlendFactor factors[]{
        MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendFactorSourceColor,
        MTLBlendFactorOneMinusSourceColor, MTLBlendFactorSourceAlpha,
        MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorDestinationAlpha,
        MTLBlendFactorOneMinusDestinationAlpha, MTLBlendFactorDestinationColor,
        MTLBlendFactorOneMinusDestinationColor, MTLBlendFactorSourceAlphaSaturated
    };
    constexpr MTLBlendOperation operations[]{
        MTLBlendOperationAdd, MTLBlendOperationSubtract, MTLBlendOperationMin,
        MTLBlendOperationMax, MTLBlendOperationReverseSubtract
    };
    color.blendingEnabled = blend.enabled;
    color.sourceRGBBlendFactor = factors[static_cast<Word>(blend.color.source)];
    color.destinationRGBBlendFactor = factors[static_cast<Word>(blend.color.destination)];
    color.rgbBlendOperation = operations[static_cast<Word>(blend.color.operation)];
    color.sourceAlphaBlendFactor = factors[static_cast<Word>(blend.alpha.source)];
    color.destinationAlphaBlendFactor = factors[static_cast<Word>(blend.alpha.destination)];
    color.alphaBlendOperation = operations[static_cast<Word>(blend.alpha.operation)];
}

// Masked channels retain the attachment value, including a prior clear.
// Neither later texture reads nor primitive counts change what is stored.
inline void configure_color_attachment(MTLRenderPipelineColorAttachmentDescriptor* color,
                                       const BlendEquations& blend, Word write_mask) {
    configure_blend(color, blend);
    color.writeMask = (write_mask & 1 ? MTLColorWriteMaskRed : MTLColorWriteMaskNone) |
                      (write_mask & 2 ? MTLColorWriteMaskGreen : MTLColorWriteMaskNone) |
                      (write_mask & 4 ? MTLColorWriteMaskBlue : MTLColorWriteMaskNone) |
                      (write_mask & 8 ? MTLColorWriteMaskAlpha : MTLColorWriteMaskNone);
}

inline void configure_blend(MTLRenderPipelineColorAttachmentDescriptor* color, BlendMode blend) {
    color.blendingEnabled = blend != BlendMode::disabled;
    color.rgbBlendOperation = MTLBlendOperationAdd;
    color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    const bool additive = blend == BlendMode::additive;
    color.destinationRGBBlendFactor = additive ? MTLBlendFactorOne : MTLBlendFactorOneMinusSourceAlpha;
    color.sourceAlphaBlendFactor = MTLBlendFactorOne;
    const bool maximum = blend == BlendMode::max_alpha;
    color.alphaBlendOperation = maximum ? MTLBlendOperationMax : MTLBlendOperationAdd;
    color.destinationAlphaBlendFactor = (maximum || additive) ? MTLBlendFactorOne : MTLBlendFactorOneMinusSourceAlpha;
}
}
