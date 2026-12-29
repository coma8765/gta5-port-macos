// Private capture regression only. A projected request has no initial render
// targets or sampled texture contents. Render one triangle per genuine pair
// with fixed synthetic bindings, not a reconstruction of the gameplay frame.
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>

#include "realtime_shader_cache.hpp"
#include "realtime_pipeline_archive.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <stdexcept>

namespace {
using namespace ps5::gpu;
constexpr unsigned side = 16;
using Tile = std::array<uint8_t, side * side * 4>;
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

id<MTLRenderPipelineState> pipeline(id<MTLDevice> device, const OrderedReplayArtifact& artifact) {
    NSError* error = nil;
    auto data = realtime_detail::retained_library_data(artifact.library);
    auto library = [device newLibraryWithData:data error:&error];
    check(library != nil, "Metal library unavailable");
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:@"vertex_main"];
    desc.fragmentFunction = [library newFunctionWithName:@"fragment_main"];
    check(desc.vertexFunction && desc.fragmentFunction, "missing entry point");
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    auto vertex = [MTLVertexDescriptor vertexDescriptor];
    for (unsigned slot = 0; slot < 2; ++slot) {
        vertex.attributes[slot].format = slot ? MTLVertexFormatUChar4Normalized : MTLVertexFormatFloat4;
        vertex.attributes[slot].offset = slot * 16;
        vertex.attributes[slot].bufferIndex = 3;
    }
    vertex.layouts[3].stride = 20;
    desc.vertexDescriptor = vertex;
    const auto start = std::chrono::steady_clock::now();
    auto state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    const auto elapsed = std::chrono::steady_clock::now() - start;
    if (!state) throw std::runtime_error(error.localizedDescription.UTF8String);
    std::cerr << "AW_PIPELINE ns=" << std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() << '\n';
    return state;
}

Tile render(id<MTLCommandQueue> queue, id<MTLRenderPipelineState> state, unsigned first) {
    auto device = queue.device;
    auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:side height:side mipmapped:NO];
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageRenderTarget;
    auto output = [device newTextureWithDescriptor:descriptor];
    descriptor.usage = MTLTextureUsageShaderRead;
    auto input = [device newTextureWithDescriptor:descriptor];
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    auto visibility = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
    check(output && input && sampler && visibility, "resource allocation");
    *static_cast<uint64_t*>(visibility.contents) = 0;
    auto region = MTLRegionMake2D(0, 0, side, side);
    Tile texels;
    for (unsigned i = 0; i < side * side; ++i) {
        texels[4*i] = 31 + 13 * (i % side);
        texels[4*i+1] = 63 + 11 * (i / side);
        texels[4*i+2] = 207;
        texels[4*i+3] = 255;
    }
    [input replaceRegion:region mipmapLevel:0 withBytes:texels.data() bytesPerRow:side*4];
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = output;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 0.25);
    pass.visibilityResultBuffer = visibility;
    auto commands = [queue commandBuffer];
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    check(encoder != nil, "encoder allocation");
    [encoder setRenderPipelineState:state];
    [encoder setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
    struct Vertex { float x, y, u, v; uint32_t color; };
    static_assert(sizeof(Vertex) == 20);
    check(first < 1u << 20, "vertex index exceeds fixture budget");
    std::vector<Vertex> vertices(first + 3);
    vertices[first] = {0, 0, 5, 5, 0xffc0e080};
    vertices[first+1] = {side, 0, 11, 5, 0xff80c0e0};
    vertices[first+2] = {0, side, 5, 11, 0xffe080c0};
    auto mesh = [device newBufferWithBytes:vertices.data() length:vertices.size()*sizeof(Vertex)
                                   options:MTLResourceStorageModeShared];
    check(mesh != nil, "vertex allocation");
    [encoder setVertexBuffer:mesh offset:0 atIndex:3];
    const uint32_t push[32]{};
    const uint32_t sizes[] = {0, 1024, 1024};
    // The viewport uses binary32 dimensions, but the UV scale reads
    // integer texel dimensions. The two bindings have distinct ABIs.
    std::array<float, 256> dimensions, uniforms;
    dimensions.fill(float(side));
    std::array<uint32_t, 256> textureExtent;
    textureExtent.fill(side);
    uniforms.fill(0.5f);
    [encoder setVertexBytes:push length:sizeof(push) atIndex:0];
    [encoder setFragmentBytes:push length:sizeof(push) atIndex:0];
    [encoder setVertexBytes:sizes length:sizeof(sizes) atIndex:25];
    [encoder setFragmentBytes:sizes length:sizeof(sizes) atIndex:25];
    [encoder setVertexBytes:dimensions.data() length:sizeof(dimensions) atIndex:1];
    [encoder setVertexBytes:textureExtent.data() length:sizeof(textureExtent) atIndex:2];
    for (unsigned i = 1; i <= 2; ++i) {
        [encoder setFragmentBytes:uniforms.data() length:sizeof(uniforms) atIndex:i];
    }
    for (unsigned i = 0; i < 4; ++i) [encoder setFragmentTexture:input atIndex:i];
    [encoder setFragmentSamplerState:sampler atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:first vertexCount:3];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    check(commands.status == MTLCommandBufferStatusCompleted, "Metal draw failed");
    check(*static_cast<uint64_t*>(visibility.contents) != 0, "empty coverage");
    Tile tile;
    [output getBytes:tile.data() bytesPerRow:side*4 fromRegion:region mipmapLevel:0];
    check(!std::equal(tile.begin(), tile.end()-4, tile.begin()+4), "unchanged or uniform target");
    return tile;
}

void run(id<MTLDevice> device, const char* directory, const char* digest) {
    auto queue = [device newCommandQueue];
    VerifiedShaderPacks cache;
    auto pack = cache.restore(directory, digest);
    check(pack && !pack->draws.empty(), "empty request");
    auto resident = cache.restore(directory, digest);
    check(resident == pack, "retained pack cache miss");
    RealtimeShaderCache bindings(directory, RealtimeShaderCache::Bootstrap::on_demand, true);
    RealtimeShaderCache::Frame frame(bindings, pack->capture);
    for (const auto& item : pack->draws) @autoreleasepool {
        check(item.draw.count >= 3, "incomplete primitive");
        validate_compiled_draw(item.artifact.draw, pack->capture, item.draw);
        auto state = pipeline(device, item.artifact);
        auto tile = render(queue, state, item.draw.first_vertex());
        bindings.remember_persisted(pack->capture, item.draw, item.artifact, digest);
        auto hit = frame.bind(item.draw);
        validate_compiled_draw(hit.draw, pack->capture, item.draw);
        check(hit.library && *hit.library == *item.artifact.library, "wrong cached shader");
        check(tile == render(queue, state, hit.draw.first_vertex), "resident readback mismatch");
        std::cout.write(reinterpret_cast<const char*>(tile.data()), tile.size());
    }
    check(std::cout.flush().good(), "output failed");
}
}

int main(int argc, char** argv) try {
    @autoreleasepool {
        check(argc == 3, "expected absolute projection directory and pack SHA-256");
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        run(device, argv[1], argv[2]);
    }
    return 0;
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
