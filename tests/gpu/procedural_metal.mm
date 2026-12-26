#import <Metal/Metal.h>
#include "gpu/shader/procedural_msl.hpp"
#include "procedural_fixture.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace ps5::gpu;
using Pixel = std::array<uint8_t,4>;
constexpr unsigned side = 16, w = 32, h = 16;
using Image = std::array<Pixel,side*side>;
using Target = std::array<Pixel,w*h>;

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

struct Inputs {
    float x, y, phase;
    uint8_t seed;
};

// Geometric oracle for procedural.s. The unequal axis resolutions keep
// U and V strictly unequal, exercising both sides of the comparison.
void verify(const Target& pixels, const Image& texels, Inputs p, bool invert, bool capped) {
    auto texel = [](double normalized) {
        const double address = normalized * side;
        check(std::abs(address - std::round(address)) > 0.01, "ambiguous nearest texel");
        return unsigned(std::clamp(std::floor(address),0.0,double(side-1)));
    };
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            const double u = (x+0.5)/w, v = (y+0.5)/h;
            const double ramp = 2*u + p.phase/2;
            const double repeat = ramp - std::floor(ramp);
            const double shift = capped ? std::min(0.5, u < v ? u : u-1)
                                        : (((u > v) != invert) ? u : 0);
            const double column = repeat/p.x + shift/8;
            const double steps = (v > 0.5 ? 3 : 1) - (u > 0.5 ? 1 : 0);
            const double row = (1+v)/8 + std::abs(v-0.5)/p.y + steps/16;
            Pixel expected = texels[texel(row)*side + texel(column)];
            // The image exports RGB only. The shader packs literal alpha
            // one. Half RTZ of normalized RGB round-trips to the same byte.
            expected[3] = 255;
            if (pixels[y*w+x] != expected) {
                std::cerr << "x=" << x << " y=" << y << " inverted=" << invert << '\n';
                throw std::runtime_error("unexpected procedural sample");
            }
        }
    }
}

void test(id<MTLDevice> device, bool invert, bool capped = false) {
    auto code = capped ? capped_ramp : procedural_fixture;
    if (invert) {
        // LLVM 19 v_cndmask_b32_sdwa v14, s26, -1.0, vcc, DWORD sources.
        code[43] = 0x021de6f9;
        code[44] = 0x8686061a;
    }
    const auto program = decode_procedural(code);
    const auto source = emit_procedural(program) + R"(
vertex ModulationInput cover(uint id [[vertex_id]]) {
    constexpr float2 corners[] = {{0,0},{1,0},{0,1},{1,0},{1,1},{0,1}};
    float2 uv = corners[id];
    return {float4(uv * float2(2,-2) + float2(-1,1),0,1), uv};
}
)";
    auto options = [MTLCompileOptions new];
    if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
    else options.fastMathEnabled = NO;
#endif
    NSError* error = nil;
    auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                        options:options error:&error];
    check(library != nil, "procedural compilation failed");
    auto descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [library newFunctionWithName:@"cover"];
    descriptor.fragmentFunction = [library newFunctionWithName:@"pixel_main"];
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    check(pipeline != nil, "procedural pipeline failed");
    auto texture = [&](unsigned width, unsigned height, MTLTextureUsage usage) {
        auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                width:width height:height mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = usage;
        return [device newTextureWithDescriptor:td];
    };
    auto input = texture(side,side,MTLTextureUsageShaderRead);
    auto output = texture(w,h,MTLTextureUsageRenderTarget);
    auto sampling = [MTLSamplerDescriptor new];
    sampling.normalizedCoordinates = YES;
    sampling.minFilter = sampling.magFilter = MTLSamplerMinMagFilterNearest;
    sampling.sAddressMode = sampling.tAddressMode = MTLSamplerAddressModeClampToEdge;
    auto sampler = [device newSamplerStateWithDescriptor:sampling];
    auto queue = [device newCommandQueue];
    check(input && output && sampler && queue, "procedural resources");

    for (auto p : {Inputs{2,4,0.125f,12}, Inputs{4,4,0.125f,23},
                   Inputs{4,2,-0.125f,41}, Inputs{2,2,-0.375f,35}}) {
        program.validate_inputs({p.x,p.y,p.phase},{1,1});
        Image texels;
        for (unsigned y = 0; y < side; ++y)
            for (unsigned x = 0; x < side; ++x)
                texels[y*side+x] = {uint8_t(11*x),uint8_t(9*y),uint8_t(p.seed+x+y),uint8_t(x+y)};
        [input replaceRegion:MTLRegionMake2D(0,0,side,side) mipmapLevel:0
                   withBytes:texels.data() bytesPerRow:side*4];
        auto commands = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = output;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        check(encoder != nil, "procedural encoder");
        const float pair[]{p.x,p.y};
        [encoder setRenderPipelineState:pipeline];
        [encoder setFragmentBytes:pair length:sizeof(pair) atIndex:0];
        [encoder setFragmentBytes:&p.phase length:sizeof(float) atIndex:1];
        [encoder setFragmentTexture:input atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        check(commands.status == MTLCommandBufferStatusCompleted, "procedural execution");
        Target pixels;
        [output getBytes:pixels.data() bytesPerRow:w*4 fromRegion:MTLRegionMake2D(0,0,w,h)
              mipmapLevel:0];
        verify(pixels, texels, p, invert, capped);
    }
}
}

int main() try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        test(device, false);
        test(device, true);
        test(device, false, true);
    }
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
