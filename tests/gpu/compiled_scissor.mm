#import <Metal/Metal.h>
#include "gpu/raster.hpp"

#include <iostream>

using namespace ps5::gpu;

static RasterState raster(Word mode, Word omit = UINT32_MAX) {
    const auto fp = [](float value) { return std::bit_cast<Word>(value); };
    const auto xy = [](Word x, Word y) { return x | (y << 16); };
    const Word pairs[]{
        0x10f, fp(4), 0x110, fp(4), 0x111, fp(-4), 0x112, fp(4),
        0x113, fp(1), 0x114, 0, 0x1e0, 0, 0x80, 0, 0x292, mode,
        0x0c, xy(1, 0), 0x0d, xy(7, 8),
        0x81, xy(0, 1), 0x82, xy(8, 7),
        0x90, xy(2, 0), 0x91, xy(8, 6),
        0x94, xy(0, 2), 0x95, xy(6, 8),
        0x242, 4
    };
    std::vector<Word> programmed;
    for (size_t i = 0; i < std::size(pairs); i += 2)
        if (pairs[i] != omit) programmed.insert(programmed.end(), {pairs[i], pairs[i + 1]});
    const Word cx_count = programmed.size() / 2 - 1;
    Snapshot memory[]{{0x1000, {reinterpret_cast<const uint8_t*>(programmed.data()),
                                programmed.size() * sizeof(Word)}}};
    const Word words[]{0xc0039f00, 0x1000, 0, 0x80000000, cx_count,
                       0xc0036400, 0x1000 + cx_count * 8, 0, 0x80000000, 1,
                       0xc0012d00, 3, 2};
    auto draws = CommandReducer{}.reduce({words, memory});
    return resolve_raster(draws.front(), 8, 8, WindowOffset::unknown, FramePolicy::generic);
}

int main() {
    @autoreleasepool {
        for (Word omitted : {0x0du, 0x292u}) {
            try {
                (void)raster(2, omitted);
                return 1;
            } catch (const Error& error) {
                if (std::string_view(error.reason) != "missing_register") return 1;
            }
        }
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        NSError* error = nil;
        auto library = [device newLibraryWithSource:@R"(
            #include <metal_stdlib>
            using namespace metal;
            vertex float4 cover(uint i [[vertex_id]]) {
                constexpr float2 p[] = {{-1, -1}, {3, -1}, {-1, 3}};
                return float4(p[i], 0, 1);
            }
            fragment float4 red() { return float4(1, 0, 0, 1); }
        )" options:nil error:&error];
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"cover"];
        desc.fragmentFunction = [library newFunctionWithName:@"red"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) return 1;
        auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                      width:8 height:8 mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageRenderTarget;
        auto texture = [device newTextureWithDescriptor:td];
        auto queue = [device newCommandQueue];
        if (!texture || !queue) return 1;
        using Pixel = std::array<uint8_t, 4>;
        bool valid = true;
        for (Word mode : {0u, 2u}) {
            const auto r = raster(mode);
            auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = texture;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:pipeline];
            [encoder setViewport:MTLViewport{r.x, r.y, r.width, r.height, 0, 1}];
            [encoder setScissorRect:MTLScissorRect{r.left, r.top, r.scissor_width, r.scissor_height}];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted) return 1;
            std::array<Pixel, 64> pixels{};
            [texture getBytes:pixels.data() bytesPerRow:8 * sizeof(Pixel)
                   fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
            unsigned red_count = 0;
            constexpr Pixel red{255, 0, 0, 255};
            for (Word y = 0; y < 8; ++y) {
                for (Word x = 0; x < 8; ++x) {
                    const auto& pixel = pixels[y * 8 + x];
                    const bool inside = x >= 2 && x < (mode ? 6 : 7) && y >= (mode ? 2 : 1) && y < 6;
                    valid &= pixel == (inside ? red : Pixel{});
                    red_count += pixel == red;
                }
            }
            std::cout << "mode=" << mode << " red_pixels=" << red_count << '\n';
        }
        return valid ? 0 : 1;
    }
}
