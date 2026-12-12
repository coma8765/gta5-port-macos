#import <Metal/Metal.h>
#include "gpu/shader/pair.hpp"
#include <iostream>

using namespace ps5::gpu;

static const char* shader = R"(
#include <metal_stdlib>
using namespace metal;
struct Vertex { float4 position [[position]]; float2 uv; };
vertex Vertex triangle(uint id [[vertex_id]], constant float4* vertices [[buffer(0)]]) {
    float4 v = vertices[id];
    return {float4(v.xy, 0, 1), v.zw};
}
fragment float4 textured(Vertex in [[stage_in]], texture2d<float> tex [[texture(0)]],
                         constant float& gain [[buffer(0)]]) {
    constexpr sampler nearest(coord::normalized, filter::nearest);
    float4 color = tex.sample(nearest, in.uv);
    return float4(color.rgb * gain, color.a);
}
)";

static int failure(const char* stage, NSError* error = nil) {
    std::cerr << stage << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

int render(const Triangle& state, const ShaderPair& pair, unsigned side, std::span<uint8_t> clear,
           std::span<uint8_t> frame) {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::cerr << "no_metal_device\n";
            return 77;
        }
        NSError* error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:shader]
                                            options:nil error:&error];
        if (!library) return failure("shader_compile ", error);
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"triangle"];
        desc.fragmentFunction = [library newFunctionWithName:@"textured"];
        auto color = desc.colorAttachments[0];
        color.pixelFormat = MTLPixelFormatRGBA8Unorm;
        color.blendingEnabled = state.source_over;
        color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        color.sourceAlphaBlendFactor = MTLBlendFactorOne;
        color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) return failure("pipeline ", error);

        auto makeTexture = [&](unsigned size, MTLTextureUsage usage) {
            auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:color.pixelFormat
                                width:size height:size mipmapped:NO];
            d.storageMode = MTLStorageModeShared;
            d.usage = usage;
            return [device newTextureWithDescriptor:d];
        };
        auto tex = makeTexture(2, MTLTextureUsageShaderRead);
        auto target = makeTexture(side, MTLTextureUsageRenderTarget);
        auto queue = [device newCommandQueue];
        auto event = [device newSharedEvent];
        if (!tex || !target || !queue || !event) return failure("metal_resources");
        [tex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0
                 withBytes:state.texture.data() bytesPerRow:8];

        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto attachment = pass.colorAttachments[0];
        attachment.texture = target;
        attachment.storeAction = MTLStoreActionStore;
        auto channel = [&](int shift) { return ((state.clear_rgba >> shift) & 255) / 255.0; };
        attachment.clearColor = MTLClearColorMake(channel(0), channel(8), channel(16), channel(24));
        for (bool draw : {false, true}) {
            attachment.loadAction = draw ? MTLLoadActionLoad : MTLLoadActionClear;
            auto buffer = [queue commandBuffer];
            auto encoder = [buffer renderCommandEncoderWithDescriptor:pass];
            if (!encoder) return failure("metal_encoder");
            if (draw) {
                [encoder setRenderPipelineState:pipeline];
                [encoder setVertexBytes:pair.vertices.data() length:sizeof(pair.vertices) atIndex:0];
                [encoder setFragmentTexture:tex atIndex:0];
                [encoder setFragmentBytes:&pair.gain length:sizeof(pair.gain) atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:state.count];
            }
            [encoder endEncoding];
            if (draw) [buffer encodeSignalEvent:event value:state.fence];
            [buffer commit];
            [buffer waitUntilCompleted];
            if (buffer.status != MTLCommandBufferStatusCompleted)
                return failure("metal_execution ", buffer.error);
            if (event.signaledValue != (draw ? state.fence : 0)) return failure("fence_order");
            [target getBytes:(draw ? frame : clear).data() bytesPerRow:side*4
                  fromRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0];
        }
        return 0;
    }
}
