// Offscreen tests for translated AW stages. The complementary entry point only
// supplies interpolants or records them. The translated entry is unchanged.
#import <Metal/Metal.h>
#include "golden.hpp"
#include <bit>
#include <iomanip>

namespace golden {
using archive_graphics::MetalStage;

static void require(bool success, const char* step, NSError* error = nil) {
    if (success) return;
    std::string detail = error.localizedDescription.UTF8String ?: "";
    if (auto pos = detail.find("error: "); pos != std::string::npos) detail.erase(0, pos);
    throw std::runtime_error(step + (detail.empty() ? std::string{} : ": " + detail));
}

static constexpr auto cover = R"(
struct Cover {
    float4 pos [[position]];
    float4 uv [[user(locn0)]];
    float4 color [[user(locn1)]];
};
vertex Cover golden_cover(uint id [[vertex_id]]) {
    float2 uv = float2((id << 1u) & 2u, id & 2u);
    return {float4(uv * float2(2, -2) + float2(-1, 1), 0, 1),
            float4(uv, 0.25f, 1), float4(0.75f, 0.5f, 0.25f, 1)};
}
)";
static constexpr auto record = R"(
struct Varyings {
    float4 a [[user(locn0)]];
    float4 b [[user(locn1)]];
};
fragment float4 golden_record(Varyings in [[stage_in]]) {
    return float4(in.b.xy, in.a.x + in.a.z, in.a.y + in.a.w);
}
)";

static void vertex_inputs(id<MTLRenderCommandEncoder> encoder, const MetalStage& stage) {
    // The real primitive program normalizes XY by a float viewport and UV by
    // an integer extent. Supply a triangle covering exactly the 2x2 target.
    require(stage.buffers.size() == 2 && stage.samples.empty() && !stage.user_words,
            "unknown primitive interface");
    constexpr float extent[] = {2,2};
    constexpr unsigned dimensions[] = {2,2};
    constexpr unsigned zero[16]{};
    for (const auto& r : stage.reads) {
        require(r.bytes <= sizeof(zero) && r.slot < 31, "unexpected primitive read");
        [encoder setVertexBytes:zero length:sizeof(zero) atIndex:r.slot];
    }
    [encoder setVertexBytes:extent length:sizeof(extent) atIndex:0];
    [encoder setVertexBytes:dimensions length:sizeof(dimensions) atIndex:4];
    constexpr unsigned shapes[] = {4,3, 4,3};
    constexpr float vertices[] = {0,0,0,0, 4,0,4,0, 0,4,0,4};
    constexpr float colors[] = {.125,.125,.125,.375, .375,.125,.125,.375, .125,.375,.125,.375};
    [encoder setVertexBytes:shapes length:sizeof(shapes) atIndex:stage.buffers[0].shape_slot];
    [encoder setVertexBytes:vertices length:sizeof(vertices) atIndex:stage.buffers[0].slot];
    [encoder setVertexBytes:colors length:sizeof(colors) atIndex:stage.buffers[1].slot];
}

static void pixel_inputs(id<MTLDevice> device, id<MTLRenderCommandEncoder> encoder,
                         const MetalStage& stage, unsigned format) {
    require(stage.buffers.empty() && stage.user_words <= 32, "unknown pixel interface");
    // Scalar reads include both prefix and isolated loads. Bound the entire
    // prefix for each slot and use different values for channels and slots.
    for (const auto& r : stage.reads) {
        std::array<float,512> data;
        require(r.slot < 31 && r.bytes <= sizeof(data) &&
                (!r.prefix() || r.offset <= sizeof(data)-r.bytes), "unexpected scalar binding");
        for (unsigned i = 0; i < data.size(); ++i) data[i] = (1 + (i + r.slot) % 7) / 8.f;
        [encoder setFragmentBytes:data.data() length:sizeof(data) atIndex:r.slot];
    }
    if (stage.user_words) {
        uint32_t words[32]{};
        for (unsigned n = 0; n < stage.user_words; ++n)
            words[n] = std::bit_cast<uint32_t>((1 + n % 4) / 8.f);
        if (format == 7 || format == 8) {
            words[0] = 7; words[1] = 41; words[2] = 93; words[3] = format == 7 ? 231 : uint32_t(-31);
        }
        words[12] = words[13] = std::bit_cast<uint32_t>(0.5f);
        words[14] = std::bit_cast<uint32_t>(0.75f);
        [encoder setFragmentBytes:words length:sizeof(words) atIndex:stage.user_slot];
    }
    auto sampling = [MTLSamplerDescriptor new];
    sampling.minFilter = sampling.magFilter = MTLSamplerMinMagFilterNearest;
    sampling.sAddressMode = sampling.tAddressMode = sampling.rAddressMode = MTLSamplerAddressModeClampToEdge;
    auto sampler = [device newSamplerStateWithDescriptor:sampling];
    require(sampler != nil, "create sampler");
    for (unsigned slot = 0; slot < stage.samples.size(); ++slot) {
        const auto& sample = stage.samples[slot];
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                      width:2 height:2 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        if (sample.volume) {
            desc.textureType = MTLTextureType3D;
            desc.depth = 2;
        }
        auto input = [device newTextureWithDescriptor:desc];
        require(input != nil, "create input texture");
        uint8_t bytes[32];
        for (unsigned i = 0; i < sizeof(bytes); ++i) bytes[i] = 17 + (i*37 + slot*53) % 222;
        [input replaceRegion:MTLRegionMake3D(0,0,0,2,2,desc.depth) mipmapLevel:0 slice:0
                   withBytes:bytes bytesPerRow:8 bytesPerImage:16];
        [encoder setFragmentTexture:input atIndex:slot];
        if (!sample.load) [encoder setFragmentSamplerState:sampler atIndex:slot];
    }
}

static void upload(id<MTLDevice> device, id<MTLRenderCommandEncoder> encoder,
                   const MetalStage& stage, const Inputs& inputs, bool vertex) {
    auto buffer = [&](unsigned slot, std::span<const uint8_t> bytes) {
        auto data = [device newBufferWithBytes:bytes.data() length:bytes.size()
                                       options:MTLResourceStorageModeShared];
        require(data != nil, "create draw buffer");
        if (vertex) [encoder setVertexBuffer:data offset:0 atIndex:slot];
        else [encoder setFragmentBuffer:data offset:0 atIndex:slot];
    };
    for (const auto& b : inputs.scalar) buffer(b.slot,b.data);
    if (!inputs.prefix.empty())
        [encoder setFragmentBytes:inputs.prefix.data() length:inputs.prefix.size_bytes() atIndex:stage.user_slot];
    if (!inputs.indexed.empty()) {
        const auto shapes = archive_graphics::indexed_shapes(inputs.indexed);
        buffer(stage.buffers.front().shape_slot,
               {reinterpret_cast<const uint8_t*>(shapes.data()),shapes.size()*sizeof(uint32_t)});
        for (size_t i = 0; i < inputs.indexed.size(); ++i)
            buffer(stage.buffers[i].slot,inputs.indexed[i].bytes);
    }
    for (size_t i = 0; i < inputs.images.size(); ++i) {
        const auto& sample = inputs.images[i];
        const auto& view = sample.image;
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                      width:view.width height:view.height mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        if (stage.samples[i].volume) {
            desc.textureType = MTLTextureType3D;
            desc.depth = sample.depth;
        }
        auto texture = [device newTextureWithDescriptor:desc];
        require(texture != nil, "create draw texture");
        [texture replaceRegion:MTLRegionMake3D(0,0,0,view.width,view.height,sample.depth) mipmapLevel:0 slice:0
                     withBytes:view.bytes.data() bytesPerRow:view.row_bytes bytesPerImage:sample.slice_bytes()];
        if (vertex) [encoder setVertexTexture:texture atIndex:i];
        else [encoder setFragmentTexture:texture atIndex:i];
        if (stage.samples[i].load) continue;
        auto settings = [MTLSamplerDescriptor new];
        settings.sAddressMode = settings.tAddressMode = settings.rAddressMode = MTLSamplerAddressModeClampToEdge;
        auto sampler = [device newSamplerStateWithDescriptor:settings];
        require(sampler != nil, "create draw sampler");
        if (vertex) [encoder setVertexSamplerState:sampler atIndex:i];
        else [encoder setFragmentSamplerState:sampler atIndex:i];
    }
}

std::string draw(const MetalStage& stage, const Interface& layout, bool pixel, const Pair* pair) {
    @autoreleasepool {
        static auto device = MTLCreateSystemDefaultDevice();
        if (!device) return {};
        std::string source = stage.source + (pair ? "" : pixel ? cover : record);
        auto options = [MTLCompileOptions new];
        if (@available(macOS 15.0, *)) options.mathMode = MTLMathModeSafe;
        else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            options.fastMathEnabled = NO;
#pragma clang diagnostic pop
        }
        NSError* error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                           options:options error:&error];
        require(library != nil, "compile Metal", error);
        auto desc = [MTLRenderPipelineDescriptor new];
        auto vertexLibrary = library;
        if (pair) {
            auto text = [NSString stringWithUTF8String:pair->vertex.source.c_str()];
            vertexLibrary = [device newLibraryWithSource:text options:options error:&error];
            require(vertexLibrary != nil, "compile primitive", error);
        }
        desc.vertexFunction = [vertexLibrary newFunctionWithName:pixel && !pair ? @"golden_cover" : @"archive_vertex"];
        desc.fragmentFunction = [library newFunctionWithName:pixel ? @"archive_pixel" : @"golden_record"];
        require(desc.vertexFunction && desc.fragmentFunction, "missing shader entry point");
        const auto format = layout.formats;
        require(!pixel || (format > 0 && format <= 9 && layout.write_mask && layout.write_mask <= 15),
                "expected one color target");
        auto type = format == 7 ? MTLPixelFormatRGBA8Uint : format == 8 ? MTLPixelFormatRGBA8Sint
                                                                      : MTLPixelFormatRGBA8Unorm;
        desc.colorAttachments[0].pixelFormat = type;
        if (pixel) {
            // Guest R is bit 0. Metal R is bit 3.
            unsigned mask = 0;
            for (unsigned c = 0; c < 4; ++c) if (layout.write_mask & (1u << c)) mask |= 8u >> c;
            desc.colorAttachments[0].writeMask = MTLColorWriteMask(mask);
        }
        auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        require(pipeline != nil, "create render pipeline", error);
        auto texture = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:type width:2 height:2 mipmapped:NO];
        texture.storageMode = MTLStorageModeShared;
        texture.usage = MTLTextureUsageRenderTarget;
        auto target = [device newTextureWithDescriptor:texture];
        auto queue = [device newCommandQueue];
        auto commands = [queue commandBuffer];
        require(target && commands, "create Metal resources");
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(1,0,1,1);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, "create render encoder");
        [encoder setRenderPipelineState:pipeline];
        if (pair) {
            upload(device,encoder,pair->vertex,pair->vertex_inputs,true);
            upload(device,encoder,stage,pair->pixel_inputs,false);
        } else if (pixel) pixel_inputs(device, encoder, stage, format);
        else vertex_inputs(encoder, stage);
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted, "execute draw", commands.error);
        uint8_t rgba[16]{};
        [target getBytes:rgba bytesPerRow:8 fromRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:0];
        std::ostringstream hex;
        for (auto c : rgba) hex << std::hex << std::setfill('0') << std::setw(2) << unsigned(c);
        return hex.str();
    }
}
} // namespace golden
