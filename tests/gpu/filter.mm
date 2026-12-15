#import <Metal/Metal.h>
#include "gpu/shader/filter_msl.hpp"
#include "gpu/shader/primitive.hpp"
#include "batch_shaders.hpp"
#include "filter_fixture.hpp"

#include <iostream>

using namespace ps5::gpu;
namespace {
constexpr int width = 32, height = 16;
using Pixel = std::array<uint8_t,4>;
using Color = std::array<float,4>;
using Image = std::array<Pixel,width * height>;

int fail(const char* what, NSError* error = nil) {
    std::cerr << what << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

// Binary source levels and dyadic coefficients make all products and
// additions exact in FP32. Evaluate the symmetric FIR independently as
// a seven-term sum in double precision, then round down to half spacing.
float oracle(const Image& input, int x, int y, int lane, bool vertical, double spacing,
             const std::array<double,4>& weights) {
    double value = 0;
    for (int tap = -3; tap <= 3; ++tap) {
        const auto offset = int(std::floor(0.5 + spacing * tap));
        const int column = vertical ? x : std::clamp(x + offset, 0, width - 1);
        const int row = vertical ? std::clamp(y + offset, 0, height - 1) : y;
        if (input[row*width + column][lane]) value += weights[std::abs(tap)];
    }
    if (!value) return 0;
    int exponent;
    const auto fraction = std::frexp(value, &exponent);
    return float(std::ldexp(std::floor(fraction * 2048), exponent - 11));
}

int exercise(id<MTLDevice> device, std::span<const Word> code, bool vertical,
             const std::array<double,4>& weights) {
    const auto source = emit_filter(decode_filter(code)) +
        emit_primitive(decode_primitive(batch_shaders::vertex), PrimitiveRoute::modulation_param1);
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
    // Preserve widened half values, including the distinction between
    // truncating and rounding to nearest. RGBA8 can conceal that difference.
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline) return fail("pipeline ", error);
    auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                           width:width height:height mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead;
    auto src = [device newTextureWithDescriptor:td];
    td.usage = MTLTextureUsageRenderTarget;
    td.pixelFormat = MTLPixelFormatRGBA32Float;
    auto dst = [device newTextureWithDescriptor:td];
    auto settings = [MTLSamplerDescriptor new];
    settings.normalizedCoordinates = YES;
    settings.minFilter = settings.magFilter = MTLSamplerMinMagFilterNearest;
    settings.sAddressMode = settings.tAddressMode = MTLSamplerAddressModeClampToEdge;
    auto sampler = [device newSamplerStateWithDescriptor:settings];
    auto queue = [device newCommandQueue];
    if (!src || !dst || !sampler || !queue) return fail("resources");

    struct Record { float x, y, u, v; Word color; };
    static_assert(sizeof(Record) == PrimitiveProgram::record_bytes);
    const Record vertices[]{
        {0,0,0,0,0}, {width,0,width,0,0}, {0,height,0,height,0},
        {width,0,width,0,0}, {width,height,width,height,0}, {0,height,0,height,0}};
    const struct { float viewport[2]; int32_t dimensions[2]; } uniforms{{width,height},{width,height}};
    const auto region = MTLRegionMake2D(0,0,width,height);
    for (float spacing : {1.0f, 2.0f, 1.375f, 0.0f}) {
        Image input{};
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                input[y*width+x] = {uint8_t((x+2*y)%7 == 2 ? 255 : 0),
                                    uint8_t((x*x+3*y)%11 < 5 ? 255 : 0),
                                    uint8_t((x < 3 || y < 2) ? 255 : 0), 255};
        [src replaceRegion:region mipmapLevel:0 withBytes:input.data() bytesPerRow:width*sizeof(Pixel)];
        auto commands = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto color = pass.colorAttachments[0];
        color.texture = dst;
        color.loadAction = MTLLoadActionClear;
        color.storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return fail("encoder");
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBytes:vertices length:sizeof(vertices) atIndex:0];
        [encoder setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
        [encoder setFragmentTexture:src atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        [encoder setFragmentBytes:&spacing length:sizeof(spacing) atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return fail("execution ", commands.error);
        std::array<Color,width * height> output{};
        [dst getBytes:output.data() bytesPerRow:width*sizeof(Color) fromRegion:region mipmapLevel:0];
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                for (int lane = 0; lane < 4; ++lane)
                    if (output[y*width+x][lane] != oracle(input,x,y,lane,vertical,spacing,weights)) {
                        std::cerr << "vertical=" << vertical << " spacing=" << spacing
                                  << " at " << x << ',' << y << " lane=" << lane << '\n';
                        return fail("filter mismatch");
                    }
    }
    return 0;
}
}

int main() try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        using namespace batch_shaders;
        if (int rc = exercise(device, horizontal_filter, false, {0.34375,0.1875,0.09375,0.046875})) return rc;
        if (int rc = exercise(device, vertical_filter, true, {0.40625,0.171875,0.09375,0.03125})) return rc;

        // Bias the center upward by three quarters of a half step at the
        // isolated impulse. The full-white alpha sum now just exceeds one.
        auto modified = std::to_array(horizontal_filter);
        constexpr float center = 0.34375f + 3 * 0x1p-14f;
        for (size_t pc : {73,75,77,79}) modified[pc] = std::bit_cast<Word>(center);
        return exercise(device, modified, false, {center,0.1875,0.09375,0.046875});
    }
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
}
