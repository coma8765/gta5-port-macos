#import <Metal/Metal.h>
#include "gpu/image_view.hpp"
#include "gpu/shader/pixel.hpp"

#include <iostream>

using namespace ps5::gpu;
using Pixel = std::array<uint8_t, 4>;

static int fail(const char* stage, NSError* error = nil) {
    std::cerr << stage << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

static int check(id<MTLDevice> device, id<MTLRenderPipelineState> pipeline, Word side) {
    // Linear RGBA8Unorm, one level, 64 texels per row. The first four
    // descriptor words control the visible extent independently of pitch.
    const Word image[]{0x10, (56u << 20) | ((side - 1) << 30),
                       0x80000000 | ((side - 1) << 14), 0x90000fac, 63, 0, 0, 0};
    const Word sampler[]{0x92, 0, 0, 0};
    constexpr std::array<Pixel, 4> texels{{
        {220,40,60,128}, {20,240,60,64}, {20,40,220,32}, {254,0,2,255}
    }};
    constexpr std::array<Pixel, 4> expected{{
        {110,20,30,128}, {10,120,30,64}, {10,20,110,32}, {127,0,1,255}
    }};
    std::vector<uint8_t> bytes(256 * side, 0xca);
    for (Word y = 0; y < side; ++y)
        for (Word x = 0; x < side; ++x)
            std::ranges::copy(texels[2*y + x], bytes.begin() + y*256 + x*4);
    const Snapshot snapshots[]{{0x1000, bytes}};
    const auto view = resolve_image(image, sampler, snapshots);
    if (view.width != side || view.height != side || view.row_bytes != 256)
        return fail("incorrect descriptor extent");

    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                   width:view.width height:view.height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    auto src = [device newTextureWithDescriptor:desc];
    desc.width = desc.height = 8;
    desc.usage = MTLTextureUsageRenderTarget;
    auto dst = [device newTextureWithDescriptor:desc];
    // Match PixelRenderer's default normalized nearest/clamp-to-edge sampler.
    auto state = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    if (!src || !dst || !state) return fail("resource");
    [src replaceRegion:MTLRegionMake2D(0, 0, view.width, view.height) mipmapLevel:0
             withBytes:view.bytes.data() bytesPerRow:view.row_bytes];

    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return fail("encoder");
    [encoder setRenderPipelineState:pipeline];
    [encoder setFragmentTexture:src atIndex:PixelSample::texture_slot];
    [encoder setFragmentSamplerState:state atIndex:PixelSample::sampler_slot];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted)
        return fail("execution ", commands.error);

    std::array<Pixel, 64> pixels{};
    [dst getBytes:pixels.data() bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    // UV centers span -0.375 through 1.375. Nearest clamping maps each
    // quadrant to its corner, including both outer rows/columns on each edge.
    for (Word y = 0; y < 8; ++y)
        for (Word x = 0; x < 8; ++x) {
            const auto index = side == 1 ? 0 : 2*(y >= 4) + (x >= 4);
            if (pixels[8*y+x] != expected[index]) {
                std::cerr << "clamp mismatch side=" << side << " x=" << x << " y=" << y << '\n';
                return 1;
            }
        }
    for (Word y = 0; y < side; ++y)
        for (Word i = 4*side; i < view.row_bytes; ++i)
            if (bytes[y*view.row_bytes + i] != 0xca) return fail("modified row padding");
    return 0;
}

int main() try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        // tests/gpu/pixel.s. Stretch the control UVs beyond every edge.
        const Word code[]{0xf0800f08, 0x00400200, 0xbf8c3f70,
                          0x100404f0, 0x100606f0, 0x100808f0,
                          0xf800180f, 0x05040302, 0xbf810000};
        const auto source = emit_pixel(decode_pixel(code)) + R"(
vertex PixelInput cover(uint id [[vertex_id]]) {
    float2 p = float2((id << 1) & 2, id & 2);
    return {float4(p * float2(2, -2) + float2(-1, 1), 0, 1), 2.0f*p - 0.5f};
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
        if (int rc = check(device, pipeline, 1)) return rc;
        return check(device, pipeline, 2);
    }
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
}
