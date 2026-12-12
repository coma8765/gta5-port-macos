#import <Metal/Metal.h>
#include "readback.hpp"
#include <chrono>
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
                         constant float& gain [[buffer(0)]],
                         constant uint& op [[buffer(1)]]) {
    constexpr sampler nearest(coord::normalized, filter::nearest);
    float4 color = tex.sample(nearest, in.uv);
    switch (op) {
        case 0: break;
        case 1: color.rgb = color.bgr; break;
        case 2: color.rgb = 1.0f - color.rgb; break;
    }
    return float4(color.rgb * gain, color.a);
}
)";

static int failure(const char* stage, NSError* error = nil) {
    std::cerr << stage << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

struct MetalRenderer::Resources {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLLibrary> library;
    id<MTLTexture> tex, target;
    id<MTLRenderPipelineState> pipeline[2]{};
    Address address{};
    std::array<uint8_t, 16> pixels{};
    unsigned uploads{};
    double compile_ms{};

    int prepare(bool blend) {
        if (!device) device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::cerr << "no_metal_device\n";
            return 77;
        }
        auto makeTexture = [&](unsigned size, MTLTextureUsage usage) {
            auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                width:size height:size mipmapped:NO];
            d.storageMode = MTLStorageModeShared;
            d.usage = usage;
            return [device newTextureWithDescriptor:d];
        };
        if (!tex) tex = makeTexture(2, MTLTextureUsageShaderRead);
        if (!target) target = makeTexture(readback_side, MTLTextureUsageRenderTarget);
        if (!queue) queue = [device newCommandQueue];
        if (!tex || !target || !queue) return failure("metal_resources");

        // Device, shader source and attachment format are fixed for the session.
        if (pipeline[blend]) return 0;
        auto start = std::chrono::steady_clock::now();
        NSError* error = nil;
        if (!library)
            library = [device newLibraryWithSource:[NSString stringWithUTF8String:shader]
                                           options:nil error:&error];
        if (!library) return failure("shader_compile ", error);
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"triangle"];
        desc.fragmentFunction = [library newFunctionWithName:@"textured"];
        auto color = desc.colorAttachments[0];
        color.pixelFormat = MTLPixelFormatRGBA8Unorm;
        color.blendingEnabled = blend;
        color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        color.sourceAlphaBlendFactor = MTLBlendFactorOne;
        color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pipeline[blend] = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        compile_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        return pipeline[blend] ? 0 : failure("pipeline ", error);
    }
};

MetalRenderer::MetalRenderer() : resources(std::make_unique<Resources>()) {}
MetalRenderer::~MetalRenderer() = default;
double MetalRenderer::compile_ms() const { return resources->compile_ms; }
std::string MetalRenderer::device_name() const {
    return resources->device ? resources->device.name.UTF8String : "";
}
unsigned MetalRenderer::uploads() const { return resources->uploads; }
unsigned MetalRenderer::pipelines() const {
    return (resources->pipeline[0] != nil) + (resources->pipeline[1] != nil);
}

int MetalRenderer::render(const Triangle& state, const ShaderPair& pair,
                          Readback& clear, Readback& frame) {
    @autoreleasepool {
        if (state.count != pair.vertices.size() || !state.fence) return failure("invalid_draw");
        constexpr unsigned side = readback_side;
        auto& r = *resources;
        if (int rc = r.prepare(state.source_over)) return rc;
        auto event = [r.device newSharedEvent];
        if (!event) return failure("metal_event");
        if (!r.uploads || state.texture_address != r.address || state.texture != r.pixels) {
            [r.tex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0
                       withBytes:state.texture.data() bytesPerRow:8];
            r.address = state.texture_address;
            r.pixels = state.texture;
            ++r.uploads;
        }

        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto attachment = pass.colorAttachments[0];
        attachment.texture = r.target;
        attachment.storeAction = MTLStoreActionStore;
        auto channel = [&](int shift) { return ((state.clear_rgba >> shift) & 255) / 255.0; };
        attachment.clearColor = MTLClearColorMake(channel(0), channel(8), channel(16), channel(24));
        for (bool draw : {false, true}) {
            attachment.loadAction = draw ? MTLLoadActionLoad : MTLLoadActionClear;
            auto buffer = [r.queue commandBuffer];
            auto encoder = [buffer renderCommandEncoderWithDescriptor:pass];
            if (!encoder) return failure("metal_encoder");
            if (draw) {
                [encoder setRenderPipelineState:r.pipeline[state.source_over]];
                [encoder setVertexBytes:pair.vertices.data() length:sizeof(pair.vertices) atIndex:0];
                [encoder setFragmentTexture:r.tex atIndex:0];
                [encoder setFragmentBytes:&pair.gain length:sizeof(pair.gain) atIndex:0];
                [encoder setFragmentBytes:&pair.color_op length:sizeof(pair.color_op) atIndex:1];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:state.count];
            }
            [encoder endEncoding];
            if (draw) [buffer encodeSignalEvent:event value:state.fence];
            [buffer commit];
            [buffer waitUntilCompleted];
            if (buffer.status != MTLCommandBufferStatusCompleted)
                return failure("metal_execution ", buffer.error);
            if (event.signaledValue != (draw ? state.fence : 0)) return failure("fence_order");
            [r.target getBytes:(draw ? frame : clear).data() bytesPerRow:side*4
                  fromRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0];
        }
        return 0;
    }
}
