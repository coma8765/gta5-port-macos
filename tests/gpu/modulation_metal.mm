#import <Metal/Metal.h>
#include "gpu/shader/modulation_msl.hpp"
#include "probe_input.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <numbers>

using namespace ps5::gpu;

namespace {
// LLVM 19 GFX1010 wave64, tests/gpu/modulation.s.
constexpr std::array<Word, modulation_words> generated{
    0xbfa00002, 0xbefc0314, 0xf4240608, 0xfa000000,
    0xf4201a86, 0xfa000570, 0xbe9a047e, 0xbefe0a7e,
    0xc8200100, 0xbf8cc07f, 0x101430f9, 0x868606f4,
    0xc8240000, 0xd541000b, 0x03cc30f4, 0xc8210101,
    0x7e14550a, 0xc8250001, 0xd541000c, 0x01aa1019,
    0x101a1509, 0x06161709, 0x101818f8, 0x201a1a80,
    0xd541800a, 0x23ca170a, 0x7e166b0c, 0x1e1a1b0a,
    0x10141618, 0x3e12150d, 0xf0800f0a, 0x00400409,
    0x00000008, 0xbf8c3f70, 0x5e100b04, 0x5e120f06,
    0xbefe041a, 0xf8001c0f, 0x00000908, 0xbf810000
};

constexpr unsigned side = 32;
using Pixel = std::array<uint8_t, 4>;
using Image = std::array<Pixel, side * side>;
struct Inputs {
    float amplitude, frequency, phase;
    bool mirror;
    uint8_t seed;
};

int fail(const char* message, NSError* error = nil) {
    std::cerr << message << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

Image texture(uint8_t seed) {
    Image result{};
    for (unsigned y = 0; y < side; ++y)
        for (unsigned x = 0; x < side; ++x)
            result[y*side + x] = {uint8_t(x*8), uint8_t(y*8), uint8_t(seed + x*5 + y),
                                  uint8_t(255 - x*3 - y*4)};
    return result;
}

bool verify(const Image& out, const Image& texels, Inputs inputs) {
    // Geometric oracle in double precision. For positive A and normalized
    // UVs the displacement is limited to half the distance to either edge.
    // Evaluate sin in radians directly, independently of V_SIN's turns.
    for (unsigned y = 0; y < side; ++y) {
        const double v = (y + 0.5) / side;
        const double wave = std::sin(inputs.frequency * v + inputs.phase);
        for (unsigned x = 0; x < side; ++x) {
            const auto column = inputs.mirror ? side - 1 - x : x;
            const double u = (column + 0.5) / side;
            const auto envelope = std::min({double(inputs.amplitude), u / 2, (1 - u) / 2});
            const double pos = (u + envelope * wave) * side;
            // Keep every probe away from nearest-filter boundaries. This
            // test compares pixels, not bit-identical transcendental results.
            if (pos < 0 || pos >= side || std::abs(pos - std::round(pos)) < 0.005) return false;
            const auto sample = static_cast<unsigned>(pos);
            // RTZ to binary16 loses less than 0.125 UNORM8 code steps in
            // [0,1], so each nearest sample returns to the original byte.
            if (out[y*side + x] != texels[y*side + sample]) {
                std::cerr << "pixel " << x << ',' << y << " expected column " << sample << '\n';
                return false;
            }
        }
    }
    return true;
}

int render(id<MTLDevice> device, const ModulationProgram& program, Image& out) {
    const auto source = emit_modulation(program) + R"(
vertex ModulationInput cover(uint id [[vertex_id]], constant uint& mirror [[buffer(0)]]) {
    constexpr float2 corners[] = {{0,0}, {1,0}, {0,1}, {1,0}, {1,1}, {0,1}};
    float2 uv = corners[id];
    float4 clip = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    if (mirror) uv.x = 1.0f - uv.x;
    return {clip, uv};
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
    if (!library) return fail("compile ", error);
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:@"cover"];
    desc.fragmentFunction = [library newFunctionWithName:@"pixel_main"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline) return fail("pipeline ", error);
    auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                           width:side height:side mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead;
    auto src = [device newTextureWithDescriptor:td];
    td.usage = MTLTextureUsageRenderTarget;
    auto dst = [device newTextureWithDescriptor:td];
    auto sampling = [MTLSamplerDescriptor new];
    sampling.normalizedCoordinates = YES;
    sampling.minFilter = sampling.magFilter = MTLSamplerMinMagFilterNearest;
    sampling.sAddressMode = sampling.tAddressMode = MTLSamplerAddressModeClampToEdge;
    auto sampler = [device newSamplerStateWithDescriptor:sampling];
    auto queue = [device newCommandQueue];
    if (!src || !dst || !sampler || !queue) return fail("resources");

    auto draw = [&](Inputs inputs) {
        const auto texels = texture(inputs.seed);
        const auto region = MTLRegionMake2D(0, 0, side, side);
        [src replaceRegion:region mipmapLevel:0 withBytes:texels.data() bytesPerRow:side*4];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto target = pass.colorAttachments[0];
        target.texture = dst;
        target.loadAction = MTLLoadActionClear;
        target.storeAction = MTLStoreActionStore;
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return fail("encoder");
        const Word mirror = inputs.mirror;
        const float parameters[]{inputs.amplitude, inputs.frequency};
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBytes:&mirror length:sizeof(mirror) atIndex:0];
        [encoder setFragmentBytes:parameters length:sizeof(parameters) atIndex:0];
        [encoder setFragmentBytes:&inputs.phase length:sizeof(float) atIndex:1];
        [encoder setFragmentTexture:src atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return fail("execution ", commands.error);
        [dst getBytes:out.data() bytesPerRow:side*4 fromRegion:region mipmapLevel:0];
        if (!verify(out, texels, inputs)) return fail("modulated pixels differ");
        return 0;
    };

    // Change one input at a time without rebuilding the pipeline.
    constexpr auto pi = std::numbers::pi_v<float>;
    for (int sign : {1, -1}) {
        if (int rc = draw({0.1875f, 0, sign*pi/2, false, 17})) return rc;
        const auto texels = texture(17);
        // Both edges taper, leaving the outermost columns unchanged.
        for (int x : {0, 1, 16, 30, 31}) {
            const int shift = x == 16 ? 6 : (x == 1 || x == 30 ? 1 : 0);
            if (out[x] != texels[x + sign*shift]) return fail("wrong edge displacement");
        }
    }
    if (int rc = draw({0.125f, 0, -pi/2, false, 17})) return rc;
    if (int rc = draw({0.125f, 2*pi, -pi/2, false, 17})) return rc;
    if (int rc = draw({0.125f, 2*pi, -pi/2, true, 17})) return rc;
    return draw({0.125f, 2*pi, -pi/2, true, 61});
}
}

int main(int argc, char** argv) try {
    ProbeInput probe;
    if (auto error = probe.read(argc, argv, resolve_modulated_fragment)) return fail(error);
    auto storage = generated;
    std::span<const Word> code = storage;
    if (probe.submission) {
        code = probe.selected.words;
    } else if (argc > 1) {
        std::ifstream file(argv[1], std::ios::binary);
        if (!file) return fail("fragment unavailable");
        file.read(reinterpret_cast<char*>(storage.data()), sizeof(storage));
        if (!file || file.peek() != std::char_traits<char>::eof() || file.bad())
            return fail("invalid modulation fragment extent");
    }
    const auto program = decode_modulation(code);
    const auto uv = program.uv();
    if (uv[0].attribute || uv[1].attribute || uv[0].channel != 0 || uv[1].channel != 1)
        return fail("unexpected UV routing");
    const auto parameters = program.parameters(), phase = program.phase();
    if (program.resource_sgpr() != 0 || program.sampler_sgpr() != 8 || program.m0_sgpr() != 20 ||
        parameters.resource_sgpr != 16 || parameters.byte_offset != 0 || parameters.words != 2 ||
        phase.resource_sgpr != 12 || phase.byte_offset != 0x570 || phase.words != 1)
        return fail("unsupported fragment bindings");
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        Image out{};
        if (int rc = render(device, program, out)) return rc;
        if (probe.output) {
            auto file = std::fopen(probe.output, "wbx");
            if (!file) return fail("cannot create new output");
            const auto written = std::fwrite(out.data(), 1, sizeof(out), file);
            if (std::fclose(file) || written != sizeof(out)) return fail("output write failed");
        }
        std::cout << "Verified modulated fragment";
        if (probe.submission) std::cout << " for draw " << probe.draw_index;
        std::cout << " with synthetic UVs, uniforms and texture, 32x32 RGBA8. No presentation.\n";
    }
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
}
