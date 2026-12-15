#pragma once
#import <Metal/Metal.h>
#include "mixed.hpp"
#include "gpu/shader/compute.hpp"

// Private bridge between the two renderer caches. Both encoders append to
// the same tracked command buffer. Only the session commits and retires it.
struct MixedEncoder {
    static int compute(ComputeRenderer&, id<MTLCommandBuffer>, const MixedDraw&,
                       ps5::gpu::ComputeProgram, id<MTLTexture> output);
    static int draw(MetalRenderer&, id<MTLCommandBuffer>, const MixedDraw&,
                    id<MTLTexture> input, id<MTLTexture> target);
};
