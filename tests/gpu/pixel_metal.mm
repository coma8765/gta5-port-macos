#import <Metal/Metal.h>
#include "gpu/shader/pixel.hpp"
#include <iostream>

using namespace ps5::gpu;

static int fail(const char* stage, NSError* error = nil) {
    std::cerr << stage << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

int main() try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        // tests/gpu/pixel.s, with a control vertex stage supplying normalized UVs.
        const Word code[]{0xf0800f08, 0x00400200, 0xbf8c3f70,
                          0x100404f0, 0x100606f0, 0x100808f0,
                          0xf800180f, 0x05040302, 0xbf810000};
        auto source = emit_pixel(decode_pixel(code)) + R"(
vertex PixelInput cover(uint id [[vertex_id]]) {
    float2 uv = float2((id << 1) & 2, id & 2);
    return {float4(uv * float2(2, -2) + float2(-1, 1), 0, 1), uv};
}
)";
        auto options = [MTLCompileOptions new];
        if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
        else options.fastMathEnabled = NO;
#endif
        NSError* error = nil;
        auto lib = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                       options:options error:&error];
        if (!lib) return fail("compile ", error);
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"cover"];
        desc.fragmentFunction = [lib newFunctionWithName:@"pixel_main"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) return fail("pipeline ", error);

        auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                               width:2 height:2 mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        d.usage = MTLTextureUsageShaderRead;
        auto src = [device newTextureWithDescriptor:d];
        d.usage = MTLTextureUsageRenderTarget;
        auto dst = [device newTextureWithDescriptor:d];
        auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        if (!src || !dst || !sampler) return fail("resource");
        using Pixels = std::array<uint8_t, 16>;
        const Pixels input{220,40,60,128, 20,240,60,64, 20,40,220,32, 254,0,2,255};
        const Pixels expected{110,20,30,128, 10,120,30,64, 10,20,110,32, 127,0,1,255};
        auto region = MTLRegionMake2D(0, 0, 2, 2);
        [src replaceRegion:region mipmapLevel:0 withBytes:input.data() bytesPerRow:8];

        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = dst;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto queue = [device newCommandQueue];
        auto buffer = [queue commandBuffer];
        auto encoder = [buffer renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return fail("encoder");
        [encoder setRenderPipelineState:pipeline];
        [encoder setFragmentTexture:src atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [buffer commit];
        [buffer waitUntilCompleted];
        if (buffer.status != MTLCommandBufferStatusCompleted) return fail("execution ", buffer.error);
        Pixels result{};
        [dst getBytes:result.data() bytesPerRow:8 fromRegion:region mipmapLevel:0];
        if (result != expected) return fail("wrong sampled pixels");
        return 0;
    }
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
}
