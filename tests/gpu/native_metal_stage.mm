#include "native_metal_stage.hpp"
#include <iostream>
#include <stdexcept>

using namespace ps5::gpu;

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// Match the indexed Metal linkage contract. The vertex shader exports two
// ordinary parameters. The rasterizer alone supplies the third input.
void test_native_barycentric(id<MTLDevice> device) {
    auto source = @"#include <metal_stdlib>\n"
                   "using namespace metal;\n"
                   "struct V { float4 pos [[position]]; float4 a [[user(locn0)]]; float4 b [[user(locn1)]]; };\n"
                   "struct F { float4 a [[user(locn0)]]; float4 b [[user(locn1)]];"
                   " float3 weights [[barycentric_coord, center_perspective]]; };\n"
                   "vertex V triangle_vs(uint i [[vertex_id]]) {"
                   " float2 xy = float2(i == 1 ? 1 : -1, i == 2 ? 1 : -1);"
                   " return V{float4(xy,0,1),float4(xy,1,0),float4(xy.yx,0,1)};"
                   "}\n"
                   "fragment float4 triangle_fs(F f [[stage_in]]) {"
                   " return f.a * f.weights.y + f.b * f.weights.z;"
                   "}";
    NSError* error = nil;
    auto library = [device newLibraryWithSource:source options:nil error:&error];
    check(library != nil, error.localizedDescription.UTF8String ?: "native barycentric library failed");
    auto descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = native_metal::resolve(device, library, @"triangle_vs", MTLFunctionTypeVertex);
    descriptor.fragmentFunction = native_metal::resolve(device, library, @"triangle_fs", MTLFunctionTypeFragment);
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    auto pipeline = native_metal::pipeline(device, descriptor, nullptr, &error);
    check(pipeline != nil, error.localizedDescription.UTF8String ?: "native barycentric link failed");
}

void test_stages(id<MTLDevice> device) {
    auto source = @"#include <metal_stdlib>\n"
                   "using namespace metal;\n"
                   "vertex float4 vertex_main(uint i [[vertex_id]]) { return float4(i,0,0,1); }\n"
                   "fragment float4 fragment_main() { return float4(1); }\n"
                   "fragment float4 archive_main() { return float4(0); }\n"
                   "kernel void compute_main(device uint* p [[buffer(0)]]) { p[0] = 1; }";
    NSError* error = nil;
    auto library = [device newLibraryWithSource:source options:nil error:&error];
    check(library != nil, error.localizedDescription.UTF8String ?: "test library failed");
    auto vertex = native_metal::resolve(device, library, @"vertex_main", MTLFunctionTypeVertex);
    auto fragment = native_metal::resolve(device, library, @"fragment_main", MTLFunctionTypeFragment);
    auto alternate = native_metal::resolve(device, library, @"archive_main", MTLFunctionTypeFragment);
    auto kernel = native_metal::resolve(device, library, @"compute_main", MTLFunctionTypeKernel);
    check(vertex && fragment && alternate && kernel, "missing valid entry");
    check(!native_metal::resolve(device, library, @"absent", MTLFunctionTypeVertex), "unknown entry");
    check(!native_metal::resolve(device, library, @"vertex_main", MTLFunctionTypeFragment), "stage mismatch");
    check(!native_metal::resolve(nil, library, @"vertex_main", MTLFunctionTypeVertex), "missing device");
    check(!native_metal::resolve(device, nil, @"vertex_main", MTLFunctionTypeVertex), "missing library");

    realtime_detail::PipelineArchive archive;
    auto descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = vertex;
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    check(!native_metal::pipeline(device, descriptor, &archive, &error), "missing fragment");
    descriptor.fragmentFunction = fragment;
    check(native_metal::pipeline(device, descriptor, nullptr, &error) != nil, "packed pipeline");
    descriptor.fragmentFunction = alternate;
    check(native_metal::pipeline(device, descriptor, &archive, &error) != nil, "archive pipeline");
    check(!native_metal::pipeline(nil, descriptor, &archive, &error), "missing pipeline device");
}
}

int main() {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        try {
            test_stages(device);
            if (@available(macOS 15, *)) {
                if (device.hasUnifiedMemory && device.supportsShaderBarycentricCoordinates)
                    test_native_barycentric(device);
            }
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
            return 1;
        }
    }
    return 0;
}
