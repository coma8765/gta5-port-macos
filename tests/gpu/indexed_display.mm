#import <Metal/Metal.h>
#include "indexed_presentation.hpp"
#include "window_shader.hpp"
#include <algorithm>
#include <span>
#include <vector>

// Use a small offscreen drawable to exercise both window inputs without
// starting AppKit. The source has already left the producer's autorelease pool.
void check_display(const ps5::gpu::IndexedPresentation& display, std::span<const uint8_t> bgra) {
    @autoreleasepool {
        auto texture = (__bridge id<MTLTexture>)display.texture.get();
        auto device = texture.device;
        auto queue = [device newCommandQueue];
        auto source = [NSString stringWithUTF8String:ps5::runtime::live_profile::window_shader];
        auto library = [device newLibraryWithSource:source options:nil error:nil];
        const auto w = display.width, h = display.height;
        const uint32_t dims[]{w,h,w,h};
        if (!library || !queue || bgra.size() != size_t(w)*h*4)
            throw std::runtime_error("window_shader_setup");
        auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                       width:w height:h mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        d.usage = MTLTextureUsageRenderTarget;
        auto output = [device newTextureWithDescriptor:d];
        std::vector<uint8_t> pixels(bgra.begin(),bgra.end());
        for (size_t i=0; i<pixels.size(); i+=4) std::swap(pixels[i],pixels[i+2]);
        auto buffer = [device newBufferWithBytes:pixels.data() length:pixels.size() options:MTLResourceStorageModeShared];
        if (!output || !buffer) throw std::runtime_error("window_shader_allocations");
        for (bool packed : {false,true}) {
            auto pipeline = [MTLRenderPipelineDescriptor new];
            pipeline.colorAttachments[0].pixelFormat = d.pixelFormat;
            pipeline.vertexFunction = [library newFunctionWithName:@"screen"];
            pipeline.fragmentFunction = [library newFunctionWithName:(packed ? @"show" : @"showTexture")];
            auto state = [device newRenderPipelineStateWithDescriptor:pipeline error:nil];
            auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = output;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto command = [queue commandBuffer];
            auto encoder = [command renderCommandEncoderWithDescriptor:pass];
            if (!encoder || !state) throw std::runtime_error("window_shader_pipeline");
            [encoder setRenderPipelineState:state];
            if (packed) [encoder setFragmentBuffer:buffer offset:0 atIndex:0];
            else [encoder setFragmentTexture:texture atIndex:0];
            [encoder setFragmentBytes:dims length:sizeof(dims) atIndex:1];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
            [command commit];
            [command waitUntilCompleted];
            if (command.status != MTLCommandBufferStatusCompleted) throw std::runtime_error("window_draw");
            [output getBytes:pixels.data() bytesPerRow:w*4 fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0];
            if (!std::ranges::equal(pixels,bgra)) throw std::runtime_error("window_color_mismatch");
        }
    }
}
