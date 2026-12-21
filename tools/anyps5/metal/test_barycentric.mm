#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gpu/metal/metal_blend.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace {
constexpr unsigned width = 64, height = 48;
struct Point { double x, y, w; };
constexpr std::array<Point, 6> points{{
    {5, 7, 0.7}, {26, 9, 1.8}, {11, 38, 3},
    {37, 5, 2.8}, {51, 40, 0.8}, {59, 11, 1.5},
}};
using Pixel = std::array<float, 4>;

id<MTLRenderPipelineState> pipeline(id<MTLDevice> device, const char* path, MTLPixelFormat format,
                                     bool packed, ps5::gpu::BlendMode blend) {
    NSError* error = nil;
    NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
    id<MTLLibrary> library = [device newLibraryWithURL:url error:&error];
    if (!library) throw std::runtime_error(error.localizedDescription.UTF8String);
    auto* desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:@"vertex_main"];
    desc.fragmentFunction = [library newFunctionWithName:@"fragment_main"];
    if (!desc.vertexFunction || !desc.fragmentFunction) throw std::runtime_error("missing_pipeline_functions");
    desc.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
    desc.colorAttachments[0].pixelFormat = format;
    ps5::gpu::configure_blend(desc.colorAttachments[0], blend);
    desc.vertexDescriptor = [MTLVertexDescriptor vertexDescriptor];
    auto* vd = desc.vertexDescriptor;
    vd.layouts[3].stride = packed ? 32 : 16;
    vd.layouts[3].stepFunction = MTLVertexStepFunctionPerVertex;
    for (unsigned index = 0; index < (packed ? 2u : 1u); ++index) {
        vd.attributes[index].format = MTLVertexFormatFloat4;
        vd.attributes[index].offset = index * 16;
        vd.attributes[index].bufferIndex = 3;
    }
    auto pso = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pso) throw std::runtime_error(error.localizedDescription.UTF8String);
    return pso;
}

std::array<double, 3> weights(const Point* p, double x, double y) {
    const auto cross = [](double ax, double ay, double bx, double by) { return ax * by - ay * bx; };
    const auto denom = cross(p[1].x - p[0].x, p[1].y - p[0].y, p[2].x - p[0].x, p[2].y - p[0].y);
    const auto v = cross(x - p[0].x, y - p[0].y, p[2].x - p[0].x, p[2].y - p[0].y) / denom;
    const auto w = cross(p[1].x - p[0].x, p[1].y - p[0].y, x - p[0].x, y - p[0].y) / denom;
    return {1 - v - w, v, w};
}

template<unsigned first_vertex>
void generated(id<MTLDevice> device, id<MTLRenderPipelineState> pso) {
    std::array<Pixel, points.size() + first_vertex> data{};
    for (std::size_t i = 0; i < points.size(); ++i) {
        const auto [x, y, w] = points[i];
        data[first_vertex + i] = {float(w * (2 * x / width - 1)), float(w * (1 - 2 * y / height)),
                                  float(w * .5), float(w)};
    }
    auto buffer = [device newBufferWithBytes:data.data() length:sizeof(data) options:MTLResourceStorageModeShared];
    auto* tex_desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                       width:width height:height mipmapped:NO];
    tex_desc.storageMode = MTLStorageModeShared;
    tex_desc.usage = MTLTextureUsageRenderTarget;
    auto texture = [device newTextureWithDescriptor:tex_desc];
    auto queue = [device newCommandQueue];
    if (!texture || !queue || !buffer) throw std::runtime_error("control_resource_creation_failed");
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto command = [queue commandBuffer];
    auto encoder = [command renderCommandEncoderWithDescriptor:pass];
    if (!encoder) throw std::runtime_error("control_encoder_creation_failed");
    [encoder setRenderPipelineState:pso];
    [encoder setVertexBuffer:buffer offset:0 atIndex:3];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:first_vertex vertexCount:points.size()];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted)
        throw std::runtime_error(command.error.localizedDescription.UTF8String);
    std::array<Pixel, width * height> pixels{};
    [texture getBytes:pixels.data() bytesPerRow:width * sizeof(Pixel)
          fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];

    unsigned checked = 0;
    double maximum_error = 0;
    double max_affine_difference = 0;
    for (unsigned triangle = 0; triangle < 2; ++triangle) {
        auto* verts = points.data() + triangle * 3;
        unsigned checked_triangle = 0;
        for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x) {
            const auto screen = weights(verts, x + .5, y + .5);
            if (screen[0] < .05 || screen[1] < .05 || screen[2] < .05) continue;
            const auto total = screen[0] / verts[0].w + screen[1] / verts[1].w + screen[2] / verts[2].w;
            const auto& pixel = pixels[y * width + x];
            for (unsigned j = 0; j < 3; ++j) {
                const auto wanted = (screen[j] / verts[j].w) / total;
                maximum_error = std::max(maximum_error, std::abs(pixel[j] - wanted));
                max_affine_difference = std::max(max_affine_difference, std::abs(screen[j] - wanted));
            }
            if (!std::isfinite(pixel[0]) || !std::isfinite(pixel[1]) || !std::isfinite(pixel[2]) || pixel[3] != 1.f)
                throw std::runtime_error("control_invalid_pixel");
            ++checked_triangle;
        }
        if (checked_triangle < 100) throw std::runtime_error("insufficient_control_coverage");
        checked += checked_triangle;
    }
    if (maximum_error > .0001 || max_affine_difference < .15)
        throw std::runtime_error("perspective_barycentric_oracle_mismatch");
    std::printf("generated pixels=%u max_error=%.8g max_affine_difference=%.8g vertex_start=%u\n",
                checked, maximum_error, max_affine_difference, first_vertex);
}
}

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc != 2 && argc != 4) return 2;
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::fputs("Metal device unavailable\n", stderr);
            return 77;
        }
        try {
            auto pso = pipeline(device, argv[1], MTLPixelFormatRGBA32Float, false, ps5::gpu::BlendMode::disabled);
            generated<1>(device, pso);
            generated<100>(device, pso);
            if (argc == 2) return 0;
            if (!pipeline(device, argv[2], MTLPixelFormatRGBA8Unorm, true, ps5::gpu::BlendMode::max_alpha))
                return 1;
            std::puts("genuine draw=20 topology=triangle_list attachment=RGBA8Unorm pso=true");
            if (!pipeline(device, argv[3], MTLPixelFormatRGBA16Float, true, ps5::gpu::BlendMode::disabled))
                return 1;
            std::puts("genuine draw=22 topology=triangle_list attachment=RGBA16Float pso=true");
        } catch (const std::exception& e) {
            std::fprintf(stderr, "%s\n", e.what());
            return 1;
        }
    }
}
