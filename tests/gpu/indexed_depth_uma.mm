#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using Word = uint32_t;
[[noreturn]] void fail(const char* reason) { throw std::runtime_error(reason); }

#include "indexed_depth_uma.inc"

constexpr Word width = 7, height = 5, covered = 3;

void draw(id<MTLDevice> device, id<MTLRenderCommandEncoder> encoder) {
    // One oversized triangle. The scissor leaves four columns at their clear values.
    auto source = @"#include <metal_stdlib>\n"
                   "using namespace metal;\n"
                   "vertex float4 vs(uint id [[vertex_id]]) {"
                   "    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.5, 1);"
                   "}";
    NSError* error = nil;
    auto library = [device newLibraryWithSource:source options:nil error:&error];
    if (!library) fail(error.localizedDescription.UTF8String ?: "test library failed");
    auto descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [library newFunctionWithName:@"vs"];
    descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    descriptor.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (!pipeline) fail(error.localizedDescription.UTF8String ?: "test pipeline failed");

    auto face = [MTLStencilDescriptor new];
    face.stencilCompareFunction = MTLCompareFunctionAlways;
    face.depthStencilPassOperation = MTLStencilOperationReplace;
    face.writeMask = 0xf0;
    auto tests = [MTLDepthStencilDescriptor new];
    tests.depthWriteEnabled = YES;
    tests.depthCompareFunction = MTLCompareFunctionGreaterEqual;
    tests.frontFaceStencil = face;
    tests.backFaceStencil = face;
    auto state = [device newDepthStencilStateWithDescriptor:tests];
    if (!state) fail("test depth state failed");
    [encoder setRenderPipelineState:pipeline];
    [encoder setDepthStencilState:state];
    [encoder setStencilReferenceValue:0x80];
    [encoder setScissorRect:MTLScissorRect{0,0,covered,height}];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

void nonuniform(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    // Odd extents and distinct row contents expose padding or coordinate errors.
    std::vector<float> initial(width*height);
    std::vector<uint8_t> stencil(width*height);
    for (size_t i = 0; i < initial.size(); ++i) {
        initial[i] = float(i)/float(initial.size()-1);
        stencil[i] = uint8_t(i*73+0x59);
    }
    const std::span depth(reinterpret_cast<const uint8_t*>(initial.data()),initial.size()*sizeof(float));
    auto reject = [&](id<MTLCommandBuffer> commands, std::string_view expected) {
        IndexedDepthUma target;
        try {
            target.prepare(device,[MTLRenderPassDescriptor new],width,height,depth,{},commands);
        } catch (const std::runtime_error& e) {
            if (expected == e.what()) return;
            throw;
        }
        fail("accepted invalid depth input");
    };
    reject(nil,"nonuniform_indexed_depth");
    for (float bad : {std::numeric_limits<float>::quiet_NaN(),1.25f}) {
        initial.back() = bad;
        reject([queue commandBuffer],"invalid_indexed_depth_value");
    }
    initial.back() = 1.0f;

    for (int variant = 0; variant < 3; ++variant) {
        const bool packed = variant != 0;
        // A varying stencil alone must also select restoration over a clear.
        if (variant == 2) for (auto& value : initial) value = 0.25f;
        auto commands = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor new];
        IndexedDepthUma target;
        if (packed) target.prepare(device,pass,width,height,depth,stencil,commands);
        else target.prepare(device,pass,width,height,depth,{},commands);
        // No draw: loading and storing the prepass must preserve every texel.
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) fail("nonuniform encoder failed");
        [encoder endEncoding];
        target.resolve(device,commands);
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.error) fail(commands.error.localizedDescription.UTF8String ?: "nonuniform submission failed");
        const auto z = target.pixels(), s = target.stencil_pixels();
        if (z.size() != depth.size() || std::memcmp(z.data(),depth.data(),depth.size()))
            fail("nonuniform depth mismatch");
        if (packed ? s != stencil : !s.empty()) fail("nonuniform stencil mismatch");
    }
}

void depth16(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    // Sweep all UNORM codes and exercise both uniform clear and restoration.
    std::vector<uint16_t> codes(256*256);
    const std::span bytes(reinterpret_cast<const uint8_t*>(codes.data()),codes.size()*sizeof(uint16_t));
    for (int value : {0,1,32767,32768,32769,65534,65535,-1}) {
        const bool clear = value == 0 || value == 65535;
        for (size_t i=0; i<codes.size(); ++i)
            codes[i] = value < 0 ? uint16_t(i) : uint16_t(value);
        auto commands = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor new];
        IndexedDepthUma target;
        target.prepare(device,pass,256,256,bytes,{},commands,true);
        if (target.texture.pixelFormat != MTLPixelFormatDepth16Unorm ||
            pass.depthAttachment.loadAction != (clear ? MTLLoadActionClear : MTLLoadActionLoad))
            fail("incorrect D16 preparation");
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) fail("D16 encoder failed");
        [encoder endEncoding];
        target.resolve(device,commands);
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.error) fail(commands.error.localizedDescription.UTF8String ?: "D16 submission failed");
        const auto z = target.pixels();
        if (z.size()!=bytes.size() || std::memcmp(z.data(),bytes.data(),bytes.size()) ||
            !target.stencil_pixels().empty()) fail("D16 roundtrip mismatch");
    }
    for (bool packed : {false,true}) {
        IndexedDepthUma target;
        try {
            target.prepare(device,[MTLRenderPassDescriptor new],256,256,
                           packed ? bytes : bytes.subspan(1),bytes.first(packed ? codes.size() : 0),nil,true);
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == (packed ? "invalid_indexed_stencil_pass" :
                                                      "invalid_indexed_depth_extent")) continue;
            throw;
        }
        fail("accepted invalid D16 input");
    }
}

void exercise(id<MTLDevice> device) {
    auto queue = [device newCommandQueue];
    if (!queue) fail("test queue failed");
    nonuniform(device,queue);
    depth16(device,queue);
    const std::vector<float> initial(width*height,0.25f);
    const std::span depth(reinterpret_cast<const uint8_t*>(initial.data()),initial.size()*sizeof(float));
    std::vector<uint8_t> stencil(width*height,0x17);
    auto reject = [&](std::span<const uint8_t> bytes, std::string_view expected) {
        IndexedDepthUma target;
        try {
            target.prepare(device,[MTLRenderPassDescriptor new],width,height,depth,bytes);
        } catch (const std::runtime_error& e) {
            if (expected == e.what()) return;
            throw;
        }
        fail("accepted invalid stencil input");
    };
    reject(std::span(stencil).first(stencil.size()-1),"invalid_indexed_stencil_extent");
    stencil.back() = 0;
    reject(stencil,"nonuniform_indexed_stencil");
    stencil.back() = 0x17;

    for (bool packed : {false,true}) {
        auto commands = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor new];
        IndexedDepthUma target;
        if (packed) target.prepare(device,pass,width,height,depth,stencil);
        else target.prepare(device,pass,width,height,depth);
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) fail("test encoder failed");
        if (packed) draw(device,encoder);
        [encoder endEncoding];
        target.resolve(device,commands);
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.error) fail(commands.error.localizedDescription.UTF8String ?: "test submission failed");
        const auto z = target.pixels(), s = target.stencil_pixels();
        if (z.size() != depth.size() || s.size() != (packed ? stencil.size() : 0))
            fail("incorrect plane lengths");
        for (size_t i = 0; i < initial.size(); ++i) {
            const bool written = packed && i % width < covered;
            float value;
            std::memcpy(&value,z.data()+i*sizeof(float),sizeof(float));
            if (value != (written ? 0.5f : 0.25f)) fail("incorrect depth");
            if (packed && s[i] != (written ? 0x87 : 0x17)) fail("incorrect stencil mask");
        }
    }
}
}

int main() {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device || !device.hasUnifiedMemory) return 77;
        if (@available(macOS 15, *)) {
            try {
                exercise(device);
            } catch (const std::exception& e) {
                std::cerr << e.what() << '\n';
                return 1;
            }
        } else return 77;
    }
    return 0;
}
