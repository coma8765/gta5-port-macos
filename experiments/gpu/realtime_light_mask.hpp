#pragma once

#import <Metal/Metal.h>
#include "gpu/compiled_draw.hpp"

#include <string_view>

namespace ps5::gpu {
// Compatibility check for a multiplicative light pass that can sample zero red across
// the whole scene. Match instructions through s_endpgm, independent of guest
// relocation, compiler version and packet offset. Only suppress RGB stores.
// The draw still executes and updates alpha and visibility queries.
template<class Digest>
bool is_light_pass(Word mask, Word blend, Word vertices, Address entry,
                         std::span<const Snapshot> snapshots, Digest digest) {
    if (mask != 15 || blend != 0x61010008 || vertices != 6) return false;
    constexpr std::size_t program_bytes = 141 * sizeof(Word);
    constexpr std::string_view light_program =
        "9c213b48c62a2866f2f9b9475da3120842a84e3364a88e5c0919a0b750a10cdd";
    for (const auto& snapshot : snapshots) {
        if (entry < snapshot.address || snapshot.data.size() < program_bytes ||
            entry - snapshot.address > snapshot.data.size() - program_bytes) continue;
        const auto code = snapshot.data.subspan(entry - snapshot.address, program_bytes);
        return digest(code) == light_program;
    }
    return false;
}

// The mask is produced earlier in this command buffer. A CPU snapshot can
// be stale. One threadgroup selects exactly one indirect draw without a
// command-buffer split or synchronous readback.
class LightMaskCheck {
    id<MTLComputePipelineState> pipeline = nil;

public:
    id<MTLBuffer> encode(id<MTLDevice> device, id<MTLCommandBuffer> commands,
                         id<MTLTexture> mask, Word first) {
        if (!pipeline) {
            NSString* source = @R"metal(
                #include <metal_stdlib>
                using namespace metal;
                kernel void check_light(texture2d<float, access::read> mask [[texture(0)]],
                                        device uint4* args [[buffer(0)]],
                                        constant uint& first [[buffer(1)]],
                                        uint lane [[thread_index_in_threadgroup]]) {
                    threadgroup uint found[128];
                    uint lit = 0;
                    for (uint i = lane; i < 320 * 180; i += 128) {
                        if (mask.read(uint2(i % 320, i / 320)).r != 0.0f) {
                            lit = 1;
                            break;
                        }
                    }
                    found[lane] = lit;
                    threadgroup_barrier(mem_flags::mem_threadgroup);
                    if (lane == 0) {
                        for (uint i = 1; i < 128; ++i) lit |= found[i];
                        args[0] = uint4(lit ? 6 : 0, 1, first, 0);
                        args[1] = uint4(lit ? 0 : 6, 1, first, 0);
                    }
                }
            )metal";
            auto library = [device newLibraryWithSource:source options:nil error:nullptr];
            auto function = [library newFunctionWithName:@"check_light"];
            if (function) pipeline = [device newComputePipelineStateWithFunction:function error:nullptr];
            if (!pipeline) throw Error{"light_mask_pipeline_failed", 0, 0, 0, "renderer"};
        }
        auto args = [device newBufferWithLength:2 * sizeof(MTLDrawPrimitivesIndirectArguments)
                                        options:MTLResourceStorageModeShared];
        if (!args) throw Error{"light_mask_arguments_failed", 0, 0, 0, "renderer"};
        auto encoder = [commands computeCommandEncoder];
        if (!encoder) throw Error{"light_mask_encoder_failed", 0, 0, 0, "renderer"};
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:mask atIndex:0];
        [encoder setBuffer:args offset:0 atIndex:0];
        [encoder setBytes:&first length:sizeof(first) atIndex:1];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
        [encoder endEncoding];
        return args;
    }
};
}
