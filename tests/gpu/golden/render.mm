// Render a translated pixel function with one 2x2 RGBA8 file per Metal slot.
// Stdout contains only the 16 readback bytes. Diagnostics go to stderr.
#import <Metal/Metal.h>
#include <cstdio>

static int fail(const char* step, NSError* error = nil) {
    std::fprintf(stderr, "%s%s%s\n", step, error ? ": " : "", error.localizedDescription.UTF8String ?: "");
    return 1;
}

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc < 3 || argc > 18) return fail("expected a Metal source file and 1 to 16 textures");
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::fprintf(stderr, "No Metal device available\n");
            return 77;
        }
        NSError* error = nil;
        auto source = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:argv[1]]
                                               encoding:NSUTF8StringEncoding error:&error];
        if (!source) return fail("read fragment source", error);
        // Top-left UV origin. Fragment centers hit (1/4, 1/4) through (3/4, 3/4).
        const char* vertex = R"(
struct GoldenVertex {
    float4 position [[position]];
    float4 uv [[user(locn0)]];
};
vertex GoldenVertex golden_cover(uint id [[vertex_id]]) {
    float2 uv = float2((id << 1u) & 2u, id & 2u);
    return {float4(uv * float2(2, -2) + float2(-1, 1), 0, 1), float4(uv, 0, 1)};
}
)";
        auto options = [MTLCompileOptions new];
        if (@available(macOS 15.0, *)) options.mathMode = MTLMathModeSafe;
        else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            options.fastMathEnabled = NO;
#pragma clang diagnostic pop
        }
        auto program = [source stringByAppendingString:[NSString stringWithUTF8String:vertex]];
        auto library = [device newLibraryWithSource:program options:options error:&error];
        if (!library) return fail("compile Metal", error);
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"golden_cover"];
        desc.fragmentFunction = [library newFunctionWithName:@"archive_pixel"];
        if (!desc.vertexFunction || !desc.fragmentFunction) return fail("missing shader entry point");
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) return fail("create render pipeline", error);

        auto texture = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                        width:2 height:2 mipmapped:NO];
        texture.storageMode = MTLStorageModeShared;
        texture.usage = MTLTextureUsageRenderTarget;
        auto target = [device newTextureWithDescriptor:texture];
        auto sampling = [MTLSamplerDescriptor new];
        sampling.minFilter = sampling.magFilter = MTLSamplerMinMagFilterNearest;
        sampling.sAddressMode = sampling.tAddressMode = MTLSamplerAddressModeClampToEdge;
        auto sampler = [device newSamplerStateWithDescriptor:sampling];
        auto queue = [device newCommandQueue];
        auto commands = [queue commandBuffer];
        if (!target || !sampler || !commands) return fail("create Metal resources");

        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 1, 1);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return fail("create render encoder");
        [encoder setRenderPipelineState:pipeline];
        auto region = MTLRegionMake2D(0, 0, 2, 2);
        texture.usage = MTLTextureUsageShaderRead;
        for (int i = 2; i < argc; ++i) {
            auto data = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[i]]];
            auto input = [device newTextureWithDescriptor:texture];
            if (data.length != 16 || !input) return fail("invalid or unavailable 2x2 input texture");
            [input replaceRegion:region mipmapLevel:0 withBytes:data.bytes bytesPerRow:8];
            [encoder setFragmentTexture:input atIndex:i-2];
            [encoder setFragmentSamplerState:sampler atIndex:i-2];
        }
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return fail("execute draw", commands.error);
        unsigned char rgba[16]{};
        [target getBytes:rgba bytesPerRow:8 fromRegion:region mipmapLevel:0];
        return std::fwrite(rgba, 1, sizeof(rgba), stdout) == sizeof(rgba) ? 0 : fail("write readback");
    }
}
