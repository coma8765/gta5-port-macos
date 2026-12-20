#import <Metal/Metal.h>
#include "realtime_light_mask.hpp"

#include <array>
#include <cstring>
#include <string_view>
#include <vector>

using namespace ps5::gpu;

static bool match_light_pass() {
    uint8_t bytes[568]{};
    const Snapshot memory[]{{0x3000, bytes}, {0x1000, bytes}};
    unsigned calls = 0;
    const auto identify = [&](std::span<const uint8_t> code) -> std::string_view {
        ++calls;
        if (code.data() != bytes + 4 || code.size() != 564) return {};
        return "9c213b48c62a2866f2f9b9475da3120842a84e3364a88e5c0919a0b750a10cdd";
    };
    constexpr Word multiply = 0x61010008;
    if (is_light_pass(14, multiply, 6, 0x1004, memory, identify) ||
        is_light_pass(15, 0x61610504, 6, 0x1004, memory, identify) ||
        is_light_pass(15, multiply, 12, 0x1004, memory, identify) ||
        is_light_pass(15, multiply, 6, 0x1008, memory, identify) ||
        is_light_pass(15, multiply, 6, UINT64_MAX, memory, identify) || calls) return false;
    if (is_light_pass(15, multiply, 6, 0x1000, memory, identify)) return false;
    for (auto address : {0x1004, 0x3004})
        if (!is_light_pass(15, multiply, 6, address, memory, identify)) return false;
    return calls == 3;
}

static bool match_mask_coverage() {
    uint8_t bytes[264]{};
    const Snapshot memory[]{{0x1000, bytes}};
    const auto identify = [&](std::span<const uint8_t> code) -> std::string_view {
        if (code.data() == bytes + 4 && code.size() == 172)
            return "09cee1b808446e0a7d8976a5258aef572996d27c2161e86029eb3d29b3dc920d";
        if (code.data() == bytes + 176 && code.size() == 88)
            return "fef67d77cb45055f68f89a0a21485533c6c8fd139a595a020b18c962c8f9dfd4";
        return {};
    };
    const auto target = rgba_tiles(0x20000, 320, 180);
    const SurfaceState clear{target.address, 1, SurfaceWriter::clear, 20};
    const SurfaceState drawn{target.address, 2, SurfaceWriter::draw, 40};
    const SurfaceState assembled{target.address, 3, SurfaceWriter::draw, 60};
    const LightMaskPass tiles{target, clear, drawn, 15, 15, 0x61610504, 48, 0x1004};
    const LightMaskPass assembly{target, drawn, assembled, 14, 15, 0x21010101, 6, 0x10b0};
    const auto match = [&](const LightMaskPass& a, const LightMaskPass& b) {
        return needs_mask_coverage(a, b, memory, identify);
    };
    if (!match(tiles, assembly)) return false;
    auto changed = assembly;
    changed.before = clear;
    if (match(tiles, changed)) return false;
    changed = assembly;
    ++changed.before.version;
    if (match(tiles, changed)) return false;
    changed = assembly;
    changed.target.address += 0x100000;
    if (match(tiles, changed)) return false;
    changed = assembly;
    changed.entry += 4;
    if (match(tiles, changed)) return false;
    changed = assembly;
    changed.vertices = 12;
    if (match(tiles, changed)) return false;
    changed = assembly;
    changed.target_mask = 15;
    if (match(tiles, changed)) return false;
    changed = assembly;
    changed.blend = tiles.blend;
    if (match(tiles, changed)) return false;
    changed = tiles;
    changed.entry -= 4;
    if (match(changed, assembly)) return false;
    changed = tiles;
    changed.before.writer = SurfaceWriter::initial;
    if (match(changed, assembly)) return false;
    changed = tiles;
    changed.shader_mask = 14;
    if (match(changed, assembly)) return false;
    changed = tiles;
    changed.blend = assembly.blend;
    if (match(changed, assembly)) return false;
    changed = tiles;
    changed.target.format = TiledPixelFormat::rg16_float;
    auto other = assembly;
    other.target = changed.target;
    return !match(changed, other);
}

int main() {
    @autoreleasepool {
        if (!match_light_pass()) return 1;
        if (!match_mask_coverage()) return 13;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        id<MTLCommandQueue> queue = [device newCommandQueue];
        constexpr NSUInteger width = 320, height = 180;
        auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:width height:height mipmapped:NO];
        descriptor.storageMode = MTLStorageModeShared;
        descriptor.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> mask = [device newTextureWithDescriptor:descriptor];
        using Arguments = MTLDrawPrimitivesIndirectArguments;
        static_assert(sizeof(Arguments) == 16);
        std::array<Arguments, 2> draws{};
        id<MTLBuffer> readback = [device newBufferWithLength:sizeof(draws) options:MTLResourceStorageModeShared];
        if (!queue || !mask || !readback) return 2;

        descriptor.width = descriptor.height = 1;
        descriptor.usage = MTLTextureUsageRenderTarget;
        auto scene = [device newTextureWithDescriptor:descriptor];
        auto library = [device newLibraryWithSource:@R"metal(
            #include <metal_stdlib>
            using namespace metal;
            vertex float4 cover(uint i [[vertex_id]]) {
                constexpr float2 p[] = {{-1,-1}, {3,-1}, {-1,3}};
                return float4(p[i % 3], 0, 1);
            }
            fragment float4 assemble() { return float4(1, 0, 0, 1); }
            fragment float4 black() { return float4(0, 0, 0, 1); }
        )metal" options:nil error:nullptr];
        if (!scene || !library) return 9;
        auto pipeline = [MTLRenderPipelineDescriptor new];
        pipeline.vertexFunction = [library newFunctionWithName:@"cover"];
        pipeline.fragmentFunction = [library newFunctionWithName:@"black"];
        pipeline.colorAttachments[0].pixelFormat = scene.pixelFormat;
        pipeline.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
        auto normal = [device newRenderPipelineStateWithDescriptor:pipeline error:nullptr];
        pipeline.colorAttachments[0].writeMask = MTLColorWriteMaskAlpha;
        auto alpha = [device newRenderPipelineStateWithDescriptor:pipeline error:nullptr];
        if (!normal || !alpha) return 10;
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = scene;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(37.0/255, 89.0/255, 173.0/255, 0);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;

        pipeline.fragmentFunction = [library newFunctionWithName:@"assemble"];
        configure_mask_coverage(pipeline.colorAttachments[0]);
        auto coverage = [device newRenderPipelineStateWithDescriptor:pipeline error:nullptr];
        if (!coverage) return 14;
        // Red zero can mean either an omitted tile or a deliberately black
        // tile. Only the former is transparent. GBA must survive this pass.
        using Pixel = std::array<uint8_t, 4>;
        for (Pixel input : {Pixel{0, 89, 173, 0}, Pixel{0, 89, 173, 255}, Pixel{106, 89, 173, 255}}) {
            pass.colorAttachments[0].clearColor = MTLClearColorMake(input[0]/255., input[1]/255.,
                                                                   input[2]/255., input[3]/255.);
            auto commands = [queue commandBuffer];
            auto render = [commands renderCommandEncoderWithDescriptor:pass];
            if (!render) return 15;
            [render setRenderPipelineState:coverage];
            [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [render endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted) return 16;
            Pixel actual{};
            [scene getBytes:actual.data() bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
            if (!input[3]) input[0] = 255;
            if (actual != input) return 17;
        }
        pass.colorAttachments[0].clearColor = MTLClearColorMake(37.0/255, 89.0/255, 173.0/255, 0);

        LightMaskCheck check;
        std::vector<uint8_t> pixels(width * height * 4);
        for (size_t i = 1; i < pixels.size(); i += 4) pixels[i] = 255;
        // Repeat the dark case to catch a stale result after the last texel was lit.
        for (Word red : {0u, 1u, 0u}) {
            pixels[pixels.size() - 4] = static_cast<uint8_t>(red);
            [mask replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0
                withBytes:pixels.data() bytesPerRow:width * 4];
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            if (!commands) return 3;
            const Word first = 42 + red * 6;
            id<MTLBuffer> args = check.encode(device, commands, mask, first);
            if (!args || args.length < sizeof(draws)) return 4;
            auto render = [commands renderCommandEncoderWithDescriptor:pass];
            if (!render) return 11;
            [render setRenderPipelineState:normal];
            [render drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:args indirectBufferOffset:0];
            [render setRenderPipelineState:alpha];
            [render drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:args indirectBufferOffset:sizeof(Arguments)];
            [render endEncoding];
            id<MTLBlitCommandEncoder> copy = [commands blitCommandEncoder];
            if (!copy) return 5;
            [copy copyFromBuffer:args sourceOffset:0 toBuffer:readback destinationOffset:0 size:sizeof(draws)];
            [copy endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted) return 6;
            Pixel pixel{};
            [scene getBytes:pixel.data() bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
            if (pixel != (red ? Pixel{0, 0, 0, 255} : Pixel{37, 89, 173, 255})) return 12;
            std::memcpy(draws.data(), readback.contents, sizeof(draws));
            if (draws[0].vertexCount != (red ? 6u : 0u) ||
                draws[1].vertexCount != (red ? 0u : 6u)) return 7;
            for (const auto& draw : draws)
                if (draw.instanceCount != 1 || draw.vertexStart != first || draw.baseInstance != 0) return 8;
        }
    }
    return 0;
}
