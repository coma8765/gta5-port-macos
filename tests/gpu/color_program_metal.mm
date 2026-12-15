#import <Metal/Metal.h>
#include "gpu/shader/color_program_msl.hpp"
#include "color_fixture.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace ps5::gpu;
using Pixel = std::array<uint8_t,4>;
using Color = std::array<float,4>;
constexpr unsigned w = 32, h = 16;
using Image = std::array<Pixel,w*h>;
using Target = std::array<Color,w*h>;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Inputs {
    float x, y, phase;
    Color color;
};

// All constants and varying inputs are dyadic. Truncate independently
// using the spacing of half values in each binade, including subnormals.
float half_down(double x) {
    if (!x) return 0;
    const int places = std::min(24,10-std::ilogb(x));
    return float(std::ldexp(std::floor(std::ldexp(x, places)),-places));
}

void verify(const Target& pixels, const Image& input, const Inputs& p, bool cancellation) {
    unsigned truncated = 0, low = 0, high = 0;
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            const double u = (x+0.5)/w * p.x, v = (y+0.5)/h * p.y;
            const bool gate = input[y*w+x][3] > 127;
            gate ? ++high : ++low;
            const double ramp = (u-p.phase)/8 - (gate ? 0.25 : 0);
            const double t = ramp - std::floor(ramp);
            const double d = (u > v ? t : 1-t) - 0.5;
            const double bias = d < 0 ? 0.25 : 0.125;
            double magnitude = (0.75*std::abs(d) + 0.125 + bias*bias)*1.5;
            if (cancellation && gate) magnitude += 0.25;
            Color expected{0,0,0,1};
            for (unsigned i = 0; i < 3; ++i) {
                const double value = std::clamp(magnitude * std::min(0.5f,p.color[i]) *
                                                (cancellation ? 4.0 : 1.5), 0., 1.);
                expected[i] = half_down(value);
                truncated += expected[i] != value;
            }
            if (pixels[y*w+x] != expected) {
                std::cerr << "x=" << x << " y=" << y << " cancellation=" << cancellation
                          << " expected";
                for (auto f : expected) std::cerr << ' ' << f;
                std::cerr << " actual";
                for (auto f : pixels[y*w+x]) std::cerr << ' ' << f;
                std::cerr << '\n';
                throw std::runtime_error("color export mismatch");
            }
        }
    }
    check(truncated && high && low, "insufficient rounding or predicate coverage");
}

void test(id<MTLDevice> device, bool cancellation) {
    std::vector<Word> code(color_fixture.begin(), color_fixture.end());
    if (cancellation) {
        // For alpha one, (1+2^-13)*(1-2^-13) rounds to one before
        // legacy MAD adds -1. Fused FMAC instead retains -2^-26.
        // Scale their difference into a visible quarter. Both paths
        // depend on runtime inputs. LLVM 19 gfx1010 wave64 encodings.
        code[12] = std::bit_cast<Word>(4.0f);
        code.insert(code.begin()+58, {
            0x102a12ff,0x3f7ff800, // v21 = (1-2^-13)*alpha
            0x102c12f3,            // v22 = -alpha
            0x562c2a13,            // v22 = FMAC(s19,v21,v22)
            0xd5410017,0x84262a13, // v23 = MAD(s19,v21,-alpha)
            0x082e2d17,            // v23 -= v22
            0x102e2eff,0x4b800000, // v23 *= 2^24
            0x06262717});          // v19 += v23
    }
    const auto program = decode_color_program(code);
    const auto source = emit_color_program(program) + R"(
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
    check(library != nil, "color compilation failed");
    auto descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [library newFunctionWithName:@"cover"];
    descriptor.fragmentFunction = [library newFunctionWithName:@"pixel_main"];
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    check(pipeline != nil, "color pipeline failed");
    auto texture = [&](MTLPixelFormat format, MTLTextureUsage usage) {
        auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                width:w height:h mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = usage;
        return [device newTextureWithDescriptor:td];
    };
    auto input = texture(MTLPixelFormatRGBA8Unorm,MTLTextureUsageShaderRead);
    auto output = texture(MTLPixelFormatRGBA32Float,MTLTextureUsageRenderTarget);
    auto sampling = [MTLSamplerDescriptor new];
    sampling.normalizedCoordinates = YES;
    sampling.minFilter = sampling.magFilter = MTLSamplerMinMagFilterNearest;
    sampling.sAddressMode = sampling.tAddressMode = MTLSamplerAddressModeClampToEdge;
    auto sampler = [device newSamplerStateWithDescriptor:sampling];
    auto queue = [device newCommandQueue];
    check(input && output && sampler && queue, "color resources");

    for (const Inputs p : {Inputs{2,2,0.125f,{0.25f,0.375f,0.75f,1+0x1p-13f}},
                           Inputs{4,2,-0.25f,{0.3125f,-0.25f,0x1p-15f,1+0x1p-13f}}}) {
        program.validate_inputs({p.x,p.y,p.phase},p.color,{1,1});
        Image texels;
        for (unsigned y = 0; y < h; ++y)
            for (unsigned x = 0; x < w; ++x) {
                const bool on = (x + 3*y)%5 < 2;
                const uint8_t alpha = cancellation ? (on ? 255 : 0) : (on ? 128 : 127);
                texels[y*w+x] = {uint8_t(5*x),uint8_t(11*y),0,alpha};
            }
        [input replaceRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0
                   withBytes:texels.data() bytesPerRow:w*4];
        auto commands = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = output;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        check(encoder != nil, "color encoder");
        const float pair[]{p.x,p.y};
        [encoder setRenderPipelineState:pipeline];
        [encoder setFragmentBytes:pair length:sizeof(pair) atIndex:0];
        [encoder setFragmentBytes:&p.phase length:sizeof(float) atIndex:1];
        [encoder setFragmentBytes:p.color.data() length:sizeof(Color) atIndex:2];
        [encoder setFragmentTexture:input atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        check(commands.status == MTLCommandBufferStatusCompleted, "color execution");
        Target pixels;
        [output getBytes:pixels.data() bytesPerRow:w*sizeof(Color) fromRegion:MTLRegionMake2D(0,0,w,h)
              mipmapLevel:0];
        verify(pixels, texels, p, cancellation);
    }
}
}

int main() try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        test(device, false);
        test(device, true);
    }
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
