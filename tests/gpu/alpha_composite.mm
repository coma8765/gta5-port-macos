#import <Metal/Metal.h>
#include "alpha_fixture.hpp"
#include "batch_shaders.hpp"
#include "gpu/shader/alpha_composite_msl.hpp"
#include "gpu/shader/primitive.hpp"

#include <cmath>
#include <iostream>

using namespace ps5::gpu;
namespace {
constexpr unsigned side = 16;
using Texel = std::array<uint8_t, 4>;
using Color = std::array<float, 4>;

// All nonzero UNORM8 values are normal in binary16. Derive the RTZ
// result in double precision using the spacing of the current binade.
float truncated(uint8_t alpha) {
    if (!alpha) return 0;
    const double x = alpha / 255.0;
    int exponent;
    const double significand = std::frexp(x, &exponent);
    return float(std::ldexp(std::floor(significand * 2048), exponent - 11));
}

int fail(const char* message, NSError* error = nil) {
    std::cerr << message << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

int run(id<MTLDevice> device) {
    const auto program = decode_alpha_composite(batch_shaders::alpha_composite);
    const auto vertex = decode_primitive(batch_shaders::vertex);
    const auto source = emit_alpha_composite(program) +
                        emit_primitive(vertex, PrimitiveRoute::modulation_param1);
    auto options = [MTLCompileOptions new];
    if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
    else options.fastMathEnabled = NO;
#endif
    NSError* error = nil;
    auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                       options:options error:&error];
    if (!library) return fail("compile ", error);
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:@"triangle"];
    desc.fragmentFunction = [library newFunctionWithName:@"pixel_main"];
    // Preserve the actual rounded floats. RGBA8 readback would also pass
    // if the emitted code omitted the guest half conversion entirely.
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline) return fail("pipeline ", error);

    const auto region = MTLRegionMake2D(0,0,side,side);
    auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                           width:side height:side mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> images[3]{};
    std::array<Texel, side * side> data[3]{};
    for (unsigned i = 0; i < 3; ++i) {
        // Distinct translations of the full [0,255] domain. RGB fields
        // deliberately differ from all three corresponding alpha bytes.
        for (unsigned j = 0; j < data[i].size(); ++j)
            data[i][j] = {uint8_t(j+1), uint8_t(j+2), uint8_t(j+3), uint8_t(j+71*i)};
        images[i] = [device newTextureWithDescriptor:td];
        if (!images[i]) return fail("source texture");
        [images[i] replaceRegion:region mipmapLevel:0 withBytes:data[i].data()
                     bytesPerRow:side * sizeof(Texel)];
    }
    td.usage = MTLTextureUsageRenderTarget;
    td.pixelFormat = MTLPixelFormatRGBA32Float;
    auto output = [device newTextureWithDescriptor:td];
    auto settings = [MTLSamplerDescriptor new];
    settings.normalizedCoordinates = YES;
    settings.minFilter = settings.magFilter = MTLSamplerMinMagFilterNearest;
    settings.sAddressMode = settings.tAddressMode = MTLSamplerAddressModeClampToEdge;
    auto sampler = [device newSamplerStateWithDescriptor:settings];
    auto queue = [device newCommandQueue];
    if (!queue || !output || !sampler) return fail("resources");

    struct Record { float x, y, u, v; Word color; };
    static_assert(sizeof(Record) == PrimitiveProgram::record_bytes);
    const struct { float viewport[2]; int32_t dimensions[2]; } uniforms{{side,side},{side,side}};
    for (unsigned rotation : {0u, 1u, 2u}) {
        const Record vertices[]{
            {0,0,0,0,0}, {side,0,side,0,0}, {0,side,0,side,0},
            {side,0,side,0,0}, {side,side,side,side,0}, {0,side,0,side,0}};
        auto commands = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto color = pass.colorAttachments[0];
        color.texture = output;
        color.loadAction = MTLLoadActionClear;
        color.storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return fail("render encoder");
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBytes:vertices length:sizeof(vertices) atIndex:0];
        [encoder setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
        for (unsigned i = 0; i < 3; ++i)
            [encoder setFragmentTexture:images[(i+rotation)%3] atIndex:i];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return fail("execution ", commands.error);
        std::array<Color, side * side> actual{};
        [output getBytes:actual.data() bytesPerRow:side * sizeof(Color) fromRegion:region mipmapLevel:0];
        for (unsigned j = 0; j < actual.size(); ++j) {
            auto alpha = [&](unsigned i) { return truncated(data[(i+rotation)%3][j][3]); };
            if (actual[j] != Color{1, alpha(1), alpha(0), alpha(2)}) {
                std::cerr << "rotation=" << rotation << " pixel=" << j << '\n';
                return fail("alpha export mismatch");
            }
        }
    }
    return 0;
}
}

int main() try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        return device ? run(device) : 77;
    }
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
}
