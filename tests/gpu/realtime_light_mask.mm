#import <Metal/Metal.h>
#include "gpu/metal/metal_blend.hpp"

#include <array>

using namespace ps5::gpu;

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        auto queue = [device newCommandQueue];
        auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:4 height:1 mipmapped:NO];
        descriptor.storageMode = MTLStorageModeShared;
        descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        auto mask = [device newTextureWithDescriptor:descriptor];
        auto scene = [device newTextureWithDescriptor:descriptor];
        auto scratch = [device newTextureWithDescriptor:descriptor];
        if (!queue || !mask || !scene || !scratch) return 1;

        auto library = [device newLibraryWithSource:@R"metal(
            #include <metal_stdlib>
            using namespace metal;
            vertex float4 cover(uint i [[vertex_id]]) {
                constexpr float2 p[] = {
                    {-1,-1}, {3,-1}, {-1,3},
                    {-1,-1}, {1,-1}, {-1,1}, {-1,1}, {1,-1}, {1,1}
                };
                return float4(p[i], 0, 1);
            }
            fragment float4 tiles(float4 p [[position]]) {
                constexpr float red[] = {0, 1.0f/3, 1, 1};
                return float4(red[uint(p.x)], 0, 0, 1);
            }
            fragment float4 assemble() { return float4(1, 1.0f/3, 0, 1); }
            fragment float4 smoothMask(float4 p [[position]], texture2d<float, access::read> tex [[texture(0)]],
                                       constant int2& step [[buffer(0)]]) {
                int2 xy = int2(p.xy);
                int2 limit = int2(tex.get_width(), tex.get_height()) - 1;
                return 0.5f * tex.read(uint2(xy)) +
                    0.25f * (tex.read(uint2(clamp(xy - step, int2(0), limit))) +
                             tex.read(uint2(clamp(xy + step, int2(0), limit))));
            }
            fragment float4 multiply(float4 p [[position]], texture2d<float, access::read> tex [[texture(0)]]) {
                return float4(float3(tex.read(uint2(p.xy)).r), 1);
            }
            fragment float4 other(float4 p [[position]], texture2d<float, access::read> tex [[texture(0)]]) {
                return float4(float3(tex.read(uint2(p.xy)).g), 1);
            }
        )metal" options:nil error:nullptr];
        if (!library) return 2;
        const auto pipeline = [&](NSString* name, Word control, Word channels) {
            auto desc = [MTLRenderPipelineDescriptor new];
            desc.vertexFunction = [library newFunctionWithName:@"cover"];
            desc.fragmentFunction = [library newFunctionWithName:name];
            desc.colorAttachments[0].pixelFormat = scene.pixelFormat;
            configure_color_attachment(desc.colorAttachments[0], decode_blend_equations(control, 0), channels);
            return [device newRenderPipelineStateWithDescriptor:desc error:nullptr];
        };
        auto tiles = pipeline(@"tiles", 0x61610504, 15);
        auto assembly = pipeline(@"assemble", 0x21010101, 14);
        auto full = pipeline(@"assemble", 0x21010101, 15);
        auto smooth = pipeline(@"smoothMask", 0x21010101, 15);
        auto multiply = pipeline(@"multiply", 0x61010008, 15);
        auto other = pipeline(@"other", 0x61010008, 15);
        if (!tiles || !assembly || !full || !smooth || !multiply || !other) return 3;

        using Pixel = std::array<uint8_t, 4>;
        constexpr Pixel dark{0, 0, 0, 255}, dim{12, 30, 58, 255}, lit{36, 90, 174, 255};
        for (NSUInteger count : {3u, 6u}) {
            // Even a transparent clear can carry a nonzero red value.
            enum class Producer { clear_zero, clear_one, opaque_black, full_write, partial };
            for (auto producer : {Producer::clear_zero, Producer::clear_one, Producer::opaque_black,
                                  Producer::full_write, Producer::partial}) {
                auto commands = [queue commandBuffer];
                auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
                auto color = pass.colorAttachments[0];
                color.texture = mask;
                color.loadAction = MTLLoadActionClear;
                color.clearColor = MTLClearColorMake(producer == Producer::clear_one, 0, 0,
                                                     producer == Producer::opaque_black);
                color.storeAction = MTLStoreActionStore;
                auto writer = [commands renderCommandEncoderWithDescriptor:pass];
                if (!writer) return 4;
                const NSUInteger start = count == 3 ? 0 : 3;
                if (producer == Producer::partial) {
                    // Explicit black, fractional and full intensity. Leave the last texel clear.
                    [writer setScissorRect:MTLScissorRect{0, 0, 3, 1}];
                    [writer setRenderPipelineState:tiles];
                    [writer drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:start vertexCount:count];
                    [writer setScissorRect:MTLScissorRect{0, 0, 4, 1}];
                }
                [writer setRenderPipelineState:(producer == Producer::full_write ? full : assembly)];
                [writer drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:start vertexCount:count];
                [writer endEncoding];

                // The same constant red export is either masked or stored. A
                // separable filter must preserve either uniform channel value.
                if (producer != Producer::partial) {
                    for (bool vertical : {false, true}) {
                        color.texture = vertical ? mask : scratch;
                        color.loadAction = MTLLoadActionDontCare;
                        auto filter = [commands renderCommandEncoderWithDescriptor:pass];
                        if (!filter) return 9;
                        const int step[2] = {!vertical, vertical};
                        [filter setFragmentBytes:step length:sizeof(step) atIndex:0];
                        [filter setFragmentTexture:(vertical ? scratch : mask) atIndex:0];
                        [filter setRenderPipelineState:smooth];
                        [filter drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:start vertexCount:count];
                        [filter endEncoding];
                    }
                    color.loadAction = MTLLoadActionClear;
                }

                // The same blend and geometry can also consume an unrelated channel.
                for (bool green : {false, true}) {
                    if (green) commands = [queue commandBuffer];
                    color.texture = scene;
                    color.clearColor = MTLClearColorMake(lit[0]/255., lit[1]/255., lit[2]/255., 0);
                    auto reader = [commands renderCommandEncoderWithDescriptor:pass];
                    if (!reader) return 5;
                    [reader setFragmentTexture:mask atIndex:0];
                    [reader setRenderPipelineState:(green ? other : multiply)];
                    [reader drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:start vertexCount:count];
                    [reader endEncoding];
                    [commands commit];
                    [commands waitUntilCompleted];
                    if (commands.status != MTLCommandBufferStatusCompleted) return 6;

                    std::array<Pixel, 4> actual{};
                    [scene getBytes:actual.data() bytesPerRow:sizeof(actual)
                          fromRegion:MTLRegionMake2D(0, 0, 4, 1) mipmapLevel:0];
                    const auto expected = green ? std::array{dim, dim, dim, dim} :
                        producer == Producer::partial ? std::array{dark, dim, lit, dark} :
                        (producer == Producer::clear_one || producer == Producer::full_write) ?
                            std::array{lit, lit, lit, lit} :
                        std::array{dark, dark, dark, dark};
                    if (actual != expected) return green ? 8 : 7;
                }
            }
        }
    }
    return 0;
}
