#include "offline_fill.hpp"
#import <Metal/Metal.h>

namespace ps5::gpu {
namespace {
// Preflight resolves every accepted register allocation to one of two
// operations. Runtime addresses, counts and scalar data are never baked in.
struct ScalarPipelines {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLComputePipelineState> buffer{}, image{};

    id<MTLComputePipelineState> prepare(bool tile, size_t at) {
        if (!device) throw Error{"metal_unavailable", at};
        auto& pipeline = tile ? image : buffer;
        if (pipeline) return pipeline;
        // Only (0,0,0) survives clipping on the supported single-texel
        // R8_UINT array. Its aligned tile byte offset is zero.
        const char* source = tile ? R"(
#include <metal_stdlib>
using namespace metal;
kernel void scalar_fill(constant uint& value [[buffer(0)]],
                        device uchar* out [[buffer(1)]],
                        uint2 p [[thread_position_in_grid]]) {
    if (p.x == 0 && p.y == 0) out[0] = uchar(value);
})" : R"(
#include <metal_stdlib>
using namespace metal;
kernel void scalar_fill(constant uint& value [[buffer(0)]],
                        device uint* out [[buffer(1)]],
                        uint x [[thread_position_in_grid]]) {
    out[x] = value;
})";
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source]
                                            options:nil error:nil];
        auto function = [library newFunctionWithName:@"scalar_fill"];
        if (!function) throw Error{"fill_metal_compile", at};
        pipeline = [device newComputePipelineStateWithFunction:function error:nil];
        if (!pipeline) throw Error{"fill_metal_pipeline", at};
        return pipeline;
    }
};
}

Resource offline_fill_metal(const SubmissionCapture& capture, const CommandEvent& cmd) {
    const auto [image, target, input, backing] = offline_fill_detail::preflight(capture, cmd);
    @autoreleasepool {
        static thread_local ScalarPipelines session;
        auto pipeline = session.prepare(image, cmd.offset);
        const size_t size = image ? 1 : backing.size();
        auto dst = [session.device newBufferWithLength:size options:MTLResourceStorageModeShared];
        auto commands = [session.queue commandBuffer];
        auto encoder = [commands computeCommandEncoder];
        if (!dst || !encoder) throw Error{"fill_metal_allocation", cmd.offset};
        auto bytes = static_cast<uint8_t*>(dst.contents);
        // Every valid store must change its low byte, even for zero fills.
        std::memset(bytes, input[0] ^ 255, size);
        [encoder setComputePipelineState:pipeline];
        [encoder setBytes:input.data() length:input.size() atIndex:0];
        [encoder setBuffer:dst offset:0 atIndex:1];
        const auto group = image ? MTLSizeMake(8,8,1) : MTLSizeMake(64,1,1);
        [encoder dispatchThreadgroups:MTLSizeMake(cmd.count,1,1) threadsPerThreadgroup:group];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted)
            throw Error{"fill_metal_execution", cmd.offset};
        for (size_t i = 0; i < size; i += 4)
            if (std::memcmp(bytes+i, input.data(), image ? 1 : 4))
                throw Error{"fill_verification_failed", cmd.offset, target+i, image ? 1u : 4u, "resource"};
        if (!image) return {target, {bytes, bytes+size}};
        Resource result{target, {backing.begin(), backing.end()}};
        result.bytes[0] = bytes[0];
        return result;
    }
}
}
