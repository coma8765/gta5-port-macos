#import <Metal/Metal.h>
#include "gpu/shader/masked_msl.hpp"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>

using namespace ps5::gpu;

namespace {
constexpr unsigned side = 16;
using Pixel = std::array<uint8_t, 4>;
using Image = std::array<Pixel, side * side>;
using Color = std::array<float, 4>;
using Key = std::array<Word, 3>;

// tests/gpu/masked.s assembled by LLVM 19 for GFX10.3 wave64.
constexpr std::array<Word, masked_words> generated{
    0xbfa00002, 0xbefc030c, 0xbe90047e, 0xbefe0a7e,
    0xc8200400, 0xc8240500, 0xc8210401, 0xc8250501,
    0xf0800f08, 0x00400408, 0xbf8c3f70, 0x7c0408f9,
    0x06869280, 0x7c040cf2, 0x7c040af9, 0x068694f2,
    0x87ea126a, 0x87ea6a14, 0x8a906a10, 0xbf840013,
    0xbefe0a10, 0xc8280000, 0xc82c0100, 0xc8300200,
    0xc8340300, 0xc8290001, 0xc82d0101, 0xc8310201,
    0xc8350301, 0x10081504, 0x100a1705, 0x100c1906,
    0x100e1b07, 0x5e100b04, 0x5e120f06, 0xbefe0410,
    0xf8001c0f, 0x00000908, 0xbf810000, 0xbefe0480,
    0xf8001c00, 0x00000000, 0xbf810000
};

int fail(const char* message, NSError* error = nil) {
    std::cerr << message << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

uint8_t product(uint8_t texel, float multiplier) {
    if (!texel || !multiplier) return 0;
    // Nonzero control products are normal binary16 values. Truncate to
    // the binade spacing, widen, then quantize to the UNORM attachment.
    const double value = texel * double(multiplier) / 255;
    const int shift = 10 - std::ilogb(value);
    const double truncated = std::ldexp(std::floor(std::ldexp(value, shift)), -shift);
    return static_cast<uint8_t>(std::nearbyint(truncated * 255));
}

int check(id<MTLDevice> device, const MaskedProgram& program, Key key, Image& out) {
    const auto source = emit_masked(program) + R"(
vertex Interpolated cover(uint id [[vertex_id]], constant float4& color [[buffer(0)]]) {
    constexpr float2 corners[] = {{0,0}, {1,0}, {0,1}, {1,0}, {1,1}, {0,1}};
    float2 uv = corners[id];
    return {float4(uv * float2(2, -2) + float2(-1, 1), 0, 1), color, float4(uv, 0, 1)};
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
    auto texture = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                           width:side height:side mipmapped:NO];
    texture.storageMode = MTLStorageModeShared;
    texture.usage = MTLTextureUsageShaderRead;
    auto src = [device newTextureWithDescriptor:texture];
    texture.usage = MTLTextureUsageRenderTarget;
    auto dst = [device newTextureWithDescriptor:texture];
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    auto queue = [device newCommandQueue];
    if (!src || !dst || !sampler || !queue) return fail("resources");

    auto draw = [&](bool all_key, Color color) {
        Image input{}, prior{}, expected{};
        for (unsigned i = 0; i < input.size(); ++i) {
            prior[i] = {uint8_t(i), 17, 93, 251};
            auto& sample = input[i];
            for (unsigned c = 0; c < 3; ++c) sample[c] = uint8_t(255 * key[c]);
            // Rows alternate alpha extremes and intermediate values for
            // both killed and surviving lanes. Adjacent lanes disagree.
            constexpr uint8_t alpha[]{0, 37, 163, 255};
            sample[3] = alpha[(i / side) % 4];
            const auto lane = i % 8;
            const bool discard = all_key || lane % 2 == 0;
            if (discard) {
                expected[i] = prior[i];
                continue;
            }
            // Three one-code near misses and a texel far from every key.
            if (lane != 7) sample[lane / 2] ^= 1;
            else sample = {53, 113, 209, sample[3]};
            for (unsigned c = 0; c < 4; ++c) expected[i][c] = product(sample[c], color[c]);
        }
        const auto region = MTLRegionMake2D(0, 0, side, side);
        [src replaceRegion:region mipmapLevel:0 withBytes:input.data() bytesPerRow:side*4];
        [dst replaceRegion:region mipmapLevel:0 withBytes:prior.data() bytesPerRow:side*4];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto target = pass.colorAttachments[0];
        target.texture = dst;
        target.loadAction = MTLLoadActionLoad;
        target.storeAction = MTLStoreActionStore;
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return fail("encoder");
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBytes:color.data() length:sizeof(Color) atIndex:0];
        [encoder setFragmentTexture:src atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return fail("execution ", commands.error);
        [dst getBytes:out.data() bytesPerRow:side*4 fromRegion:region mipmapLevel:0];
        if (out != expected) return fail(all_key ? "all-key changed MRT0" : "mixed-mask pixels differ");
        return 0;
    };
    constexpr Color tint{0.75f, 0.625f, 0.375f, 0.875f};
    if (int rc = draw(true, tint)) return rc;
    // With a black key, all surviving RGB products are now also black.
    // Testing the products instead of the raw sample would kill them.
    if (int rc = draw(false, {0,0,0,1})) return rc;
    return draw(false, tint);
}
}

int main(int argc, char** argv) try {
    if (argc > 3) return fail("expected [entry.bin [out.rgba]]");
    auto code = generated;
    if (argc > 1) {
        std::ifstream file(argv[1], std::ios::binary);
        if (!file) return fail("fragment unavailable");
        file.read(reinterpret_cast<char*>(code.data()), sizeof(code));
        if (!file || file.peek() != std::char_traits<char>::eof() || file.bad())
            return fail("invalid masked fragment extent");
    }
    const auto program = decode_masked(code);
    const auto& products = program.products();
    if (products.resource_sgpr() != 0 || products.sampler_sgpr() != 8 || products.m0_sgpr() != 12)
        return fail("unsupported fragment bindings");
    const auto uv = products.uv();
    for (Word i = 0; i < uv.size(); ++i)
        if (uv[i].attribute != 1 || uv[i].channel != i) return fail("unexpected UV routing");
    const auto rgba = products.rgba();
    for (Word i = 0; i < rgba.size(); ++i)
        if (rgba[i].sampled != i || rgba[i].input.attribute != 0 || rgba[i].input.channel != i)
            return fail("unexpected RGBA routing");

    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        Image out{};
        if (argc == 1) {
            if (program.key() != Key{0,1,1}) return fail("incorrect generated key");
            // R and G use SDWA and B uses VOPC. Exercise each independent
            // equality operand with both inline constants, including black.
            for (Word bits = 0; bits < 8; ++bits) {
                const Key key{bits & 1, (bits >> 1) & 1, bits >> 2};
                if (key == program.key()) continue;
                auto variant = generated;
                variant[12] = key[0] ? 0x068692f2 : 0x06869280;
                variant[15] = key[1] ? 0x068694f2 : 0x06869480;
                variant[13] = key[2] ? 0x7c040cf2 : 0x7c040c80;
                if (int rc = check(device, decode_masked(variant), key, out)) return rc;
            }
        }
        if (int rc = check(device, program, program.key(), out)) return rc;
        if (argc == 3) {
            auto file = std::fopen(argv[2], "wbx");
            if (!file) return fail("cannot create new output");
            const auto written = std::fwrite(out.data(), 1, sizeof(out), file);
            if (std::fclose(file) || written != sizeof(out)) return fail("output write failed");
        }
        std::cout << "Verified masked fragment with synthetic vertices and texture, 16x16 RGBA8. "
                     "No presentation.\n";
    }
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
}
