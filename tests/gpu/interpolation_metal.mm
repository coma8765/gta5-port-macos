#import <Metal/Metal.h>
#include "gpu/shader/interpolation_msl.hpp"
#include "gpu/shader/fragment_resource.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string_view>

using namespace ps5::gpu;

namespace {
constexpr unsigned side = 16;
using Texels = std::array<uint8_t, 4 * 4 * 4>;
using Pixels = std::array<uint8_t, side * side * 4>;

Texels make_texture() {
    // Odd codes coprime to 255 keep exact products away from half boundaries.
    constexpr uint8_t levels[]{23, 37, 53, 71, 83, 101, 113, 131,
                               149, 161, 179, 193, 209, 223, 239, 253};
    Texels texels{};
    for (unsigned i = 0; i < 16; ++i)
        for (unsigned c = 0; c < 4; ++c)
            texels[4 * i + c] = levels[(5 * i + 4 * c) % 16];
    return texels;
}

uint8_t product(uint8_t sample, unsigned numerator) {
    // All generated products lie in the positive normal binary16 range.
    // Truncate to eleven significant bits, then quantize the widened value.
    const double value = sample * numerator / (255.0 * 2 * side);
    const int shift = 10 - std::ilogb(value);
    const auto truncated = std::ldexp(std::floor(std::ldexp(value, shift)), -shift);
    return static_cast<uint8_t>(std::nearbyint(truncated * 255));
}

Pixels reference(const Texels& texels, bool reroute = false) {
    Pixels result{};
    for (unsigned y = 0; y < side; ++y) {
        for (unsigned x = 0; x < side; ++x) {
            const unsigned u = 2 * x + 1, v = 2 * y + 1;
            const unsigned color[]{u, v, 2 * side - u, 2 * side - v};
            const auto texel = 4 * (reroute ? 4 * (x / 4) + y / 4 : 4 * (y / 4) + x / 4);
            for (unsigned c = 0; c < 4; ++c) {
                // Rerouted control exports BGRA after swapping attr0.xy.
                constexpr unsigned bgra[]{2, 1, 0, 3};
                constexpr unsigned grba[]{1, 0, 2, 3};
                const auto sample = reroute ? bgra[c] : c;
                const auto channel = reroute ? grba[sample] : c;
                result[4 * (side * y + x) + c] = product(texels[texel + sample], color[channel]);
            }
        }
    }
    return result;
}

int fail(const char* stage, NSError* error = nil) {
    std::cerr << stage << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

int render(id<MTLDevice> device, const InterpolationProgram& program,
           const Texels& texels, Pixels& out) {
    auto source = emit_interpolation(program) + R"(
vertex Interpolated cover(uint id [[vertex_id]]) {
    constexpr float2 corners[] = {{0,0}, {1,0}, {0,1}, {1,0}, {1,1}, {0,1}};
    float2 uv = corners[id];
    return {float4(uv * float2(2, -2) + float2(-1, 1), 0, 1),
            float4(uv, 1.0f - uv), float4(uv, 0, 1)};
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

    auto texture = [device](NSUInteger size, MTLTextureUsage usage) {
        auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                            width:size height:size mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        d.usage = usage;
        return [device newTextureWithDescriptor:d];
    };
    auto src = texture(4, MTLTextureUsageShaderRead);
    auto dst = texture(side, MTLTextureUsageRenderTarget);
    auto sampling = [MTLSamplerDescriptor new];
    sampling.normalizedCoordinates = YES;
    sampling.minFilter = sampling.magFilter = MTLSamplerMinMagFilterNearest;
    sampling.sAddressMode = sampling.tAddressMode = MTLSamplerAddressModeClampToEdge;
    auto sampler = [device newSamplerStateWithDescriptor:sampling];
    if (!src || !dst || !sampler) return fail("resource");
    [src replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0
             withBytes:texels.data() bytesPerRow:16];

    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto queue = [device newCommandQueue];
    auto buffer = [queue commandBuffer];
    auto encoder = [buffer renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return fail("encoder");
    [encoder setRenderPipelineState:pipeline];
    [encoder setFragmentTexture:src atIndex:0];
    [encoder setFragmentSamplerState:sampler atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [encoder endEncoding];
    [buffer commit];
    [buffer waitUntilCompleted];
    if (buffer.status != MTLCommandBufferStatusCompleted) return fail("execution ", buffer.error);
    [dst getBytes:out.data() bytesPerRow:side * 4 fromRegion:MTLRegionMake2D(0, 0, side, side)
      mipmapLevel:0];
    return 0;
}
}

int main(int argc, char** argv) try {
    const bool submission = argc >= 2 && std::string_view(argv[1]) == "--submission";
    if (submission ? (argc < 4 || argc > 5) : argc > 3)
        return fail("expected [fragment.bin [out.rgba]] or "
                    "--submission capture.ps5s DRAW_INDEX [out.rgba] (zero-based)");
    const char* output = argc == (submission ? 5 : 3) ? argv[argc - 1] : nullptr;
    // GFX10.3 straight-line fragment assembled from tests/gpu/interpolation.s.
    constexpr Word generated[]{
        0xbfa00001, 0xbefc030c, 0xbeea047e, 0xbefe0a7e, 0xc8200400,
        0xc8240500, 0xc8300200, 0xc8280000, 0xc8250501, 0xc8210401,
        0xf0800f08, 0x00400408, 0xc82c0100, 0xc8000300, 0xc8290001,
        0xc8310201, 0xc82d0101, 0xc8010301, 0xbf8c3f70, 0x1008090a,
        0x100a1705, 0x100c1906, 0x100e0f00, 0x5e120f06, 0x5e100b04,
        0xbefe046a, 0xf8001c0f, 0x00000908, 0xbf810000,
    };
    std::span<const Word> code = generated;
    std::array<Word, max_interpolation_words + 1> storage{};
    WordBuffer selected;
    std::size_t draw_index{};
    if (submission) {
        const std::string_view token(argv[3]);
        const auto end = token.data() + token.size();
        const auto parsed = std::from_chars(token.data(), end, draw_index);
        if (parsed.ec != std::errc{} || parsed.ptr != end || (token.size() > 1 && token[0] == '0'))
            return fail("invalid draw index");

        std::ifstream file(argv[2], std::ios::binary);
        if (!file) return fail("submission unavailable");
        std::vector<uint8_t> bytes(max_submission_bytes + 1);
        file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
        if (file.bad() || !file.eof()) return fail("submission read failed or oversize");
        bytes.resize(file.gcount());
        // Only the fragment comes from the selected draw. Keep the probe's
        // generated vertex stage, texture and numeric oracle unchanged.
        selected = resolve_interpolated_fragment(decode_submission(bytes), draw_index);
        code = selected.words;
    } else if (argc >= 2) {
        std::ifstream file(argv[1], std::ios::binary);
        if (!file) return fail("fragment unavailable");
        file.read(reinterpret_cast<char*>(storage.data()), sizeof(storage));
        const auto n = file.gcount();
        if (file.bad() || !file.eof() || n <= 0 || n % sizeof(Word))
            return fail("invalid fragment extent");
        code = std::span(storage).first(n / sizeof(Word));
        if (code.back() != 0xbf810000) return fail("expected fragment through s_endpgm");
    }
    const auto program = decode_interpolation(code);
    if (program.resource_sgpr() != 0 || program.sampler_sgpr() != 8 || program.m0_sgpr() != 12)
        return fail("unsupported fragment bindings");

    // The binary probe checks one known interface against an independent
    // oracle. Reject other valid programs even if some pixels coincide.
    const auto uv = program.uv();
    for (Word i = 0; i < uv.size(); ++i)
        if (uv[i].attribute != 1 || uv[i].channel != i)
            return fail("unexpected UV routing");
    const auto rgba = program.rgba();
    for (Word i = 0; i < rgba.size(); ++i)
        if (rgba[i].sampled != i || rgba[i].input.attribute != 0 || rgba[i].input.channel != i)
            return fail("unexpected RGBA routing");

    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        const auto texels = make_texture();
        Pixels out{};
        if (int rc = render(device, program, texels, out)) return rc;
        if (out != reference(texels)) return fail("interpolated pixels differ");
        if (argc == 1) {
            // Exchange UV and RG independently, then pack the products as BGRA.
            auto routed = std::to_array(generated);
            for (auto i : {4, 5, 8, 9, 7, 12, 14, 16}) routed[i] ^= 0x100;
            routed[23] = 0x5e120f04;
            routed[24] = 0x5e100b06;
            if (int rc = render(device, decode_interpolation(routed), texels, out)) return rc;
            if (out != reference(texels, true)) return fail("incorrect interpolant or export routing");
        }
        if (output) {
            auto file = std::fopen(output, "wbx");
            if (!file) return fail("cannot create new output");
            const auto written = std::fwrite(out.data(), 1, out.size(), file);
            if (std::fclose(file) || written != out.size()) return fail("output write failed");
        }
    }
    if (submission)
        std::cout << "Verified fragment for draw " << draw_index
                  << " with synthetic vertices and texture, 16x16 RGBA8. No presentation.\n";
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << " at offset " << e.offset << '\n';
    return 1;
}
