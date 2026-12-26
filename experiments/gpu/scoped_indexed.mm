#include "scoped_indexed.hpp"
#include "indexed_texture_lease.hpp"
#include "scoped_mip.hpp"
#include <cmath>
#include "gpu/metal/metal_blend.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <cstring>
#include <stdexcept>

namespace ps5::gpu {
namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

// The verified mask shaders load different float4 descriptor ranges.
// Repack only the consumed lanes, with a separate variant selector.
struct MaskParameters {
    std::array<float,4> shape{};
    std::array<float,4> tint{1,1,1,0};
    std::array<float,4> blue{}, base{}, red{};
};
MaskParameters mask_parameters(std::span<const uint8_t> bytes) {
    MaskParameters result;
    if (bytes.size() == 144) {
        // Two scalar x8 reads at 0x20 and 0x50. Fourth lanes and the
        // final two words are unused by the fragment program.
        std::memcpy(result.blue.data(), bytes.data() + 32, 12);
        std::memcpy(result.base.data(), bytes.data() + 48, 12);
        std::memcpy(result.red.data(), bytes.data() + 80, 12);
        std::memcpy(result.shape.data(), bytes.data() + 96, 8);
        result.tint[3] = 2;
    } else if (bytes.size() == 96) {
        std::memcpy(result.shape.data(), bytes.data() + 40, 12);
        std::memcpy(result.tint.data(), bytes.data() + 16, 12);
        result.tint[3] = 1;
    } else {
        require(bytes.size() == 64, "invalid_indexed_mask");
        std::memcpy(result.shape.data(), bytes.data() + 8, 16);
    }
    return result;
}

void validate(uint32_t width, uint32_t height, std::span<const ScopedIndexedDraw> draws) {
    require(width && height && width <= 16384 && height <= 16384 &&
            uint64_t(width) * height <= (64u << 20), "invalid_indexed_extent");
    require(!draws.empty() && draws.size() <= 4096, "invalid_indexed_draw_count");
    size_t remaining = 64u << 20;
    for (const auto& draw : draws) {
        const bool mask = !draw.coverage.empty();
        require(draw.matrix.size() == 64 && draw.controls.size() == (mask ? 32 : 16) &&
                draw.rgba.size() == (draw.coverage.size() == 144 ? scoped_small_mip_bytes :
                                     draw.coverage.size() == 96 ? scoped_rect_mip_bytes : mask ? scoped_mip_bytes : 4) &&
                !draw.vertices.empty() && draw.vertices.size() % 40 == 0 &&
                !draw.indices.empty() && draw.indices.size() % 3 == 0, "invalid_indexed_inputs");
        if (mask) {
            require(&draw != &draws.front(), "invalid_indexed_mask");
            float effect;
            std::memcpy(&effect, draw.controls.data() + 16, 4);
            require(effect == 0, "unsupported_indexed_effect");
            const auto params = mask_parameters(draw.coverage);
            for (auto lanes : {params.shape, params.tint, params.blue, params.base, params.red})
                for (float f : lanes) require(std::isfinite(f), "invalid_indexed_mask");
            require((draw.coverage.size() == 144 || params.shape[0] > 0) &&
                    draw.rgba.size() <= remaining, "invalid_indexed_mask");
            remaining -= draw.rgba.size();
        }
        require(draw.vertices.size() <= remaining &&
                draw.indices.size() <= (remaining - draw.vertices.size()) / sizeof(uint32_t),
                "indexed_input_budget");
        remaining -= draw.vertices.size() + draw.indices.size_bytes();
        for (auto index : draw.indices)
            require(index < draw.vertices.size() / 40, "indexed_vertex_out_of_range");
    }

    // UNORM readback can round translucent alpha to 255. Prove opacity
    // before blending and use the transparent clear only to detect holes.
    const auto& first = draws.front();
    uint32_t control_z;
    std::memcpy(&control_z, first.controls.data() + 8, sizeof(control_z));
    require(first.rgba[3] == 255 && (control_z & 0x7fffffffu) == 0,
            "nonopaque_indexed_first_draw");
    for (auto index : first.indices)
        require(first.vertices[size_t(index) * 40 + 35] == 255, "nonopaque_indexed_first_draw");
}

// Source-over modulation with a 2D affine transform and optional contrast
// and transfer. Preserve the checked profile's binary32 rounding at each step.
constexpr char source[] = R"msl(
#include <metal_stdlib>
using namespace metal;
struct Vertex {
    packed_float4 uv;
    packed_float2 auxiliary;
    packed_float2 position;
    uchar4 color;
    uint padding;
};
static_assert(sizeof(Vertex) == 40, "stream layout");
struct Varyings {
    float4 position [[position]];
    float4 tint;
    float4 uv;
};

float linearize(float channel) {
    #pragma clang fp contract(off)
    float c = max(6.103519991e-05f, channel);
    if (channel <= 0.04045f) return 0.07739938051f * c;
    return exp2(2.4f * log2(abs(0.9478673339f * c + 0.05213269964f)));
}

vertex Varyings transform_vertex(uint index [[vertex_id]],
                                device const Vertex* vertices [[buffer(0)]],
                                constant float4x4& matrix [[buffer(1)]]) {
    #pragma clang fp contract(off)
    float2 p = float2(vertices[index].position);
    float4 c = float4(vertices[index].color) / 255.0f;
    Varyings v;
    v.position = matrix[0] * p.x + (matrix[1] * p.y + matrix[3]);
    v.tint = float4(linearize(c.b), linearize(c.g), linearize(c.r), c.a);
    v.uv = float4(vertices[index].uv);
    return v;
}

float encode_channel(float c, float exponent) {
    #pragma clang fp contract(off)
    float p = exponent * log2(abs(c));
    if (p < -8.319313049f) return 12.92f * exp2(p);
    return 1.055f * exp2(0.4166666567f * p) - 0.055f;
}

// Widen a binary16 round-toward-zero export without hardware half flushing.
float export_channel(float x) {
    uint bits = as_type<uint>(x);
    uint sign = bits & 0x80000000u;
    uint e = (bits >> 23) & 255u;
    if (e < 103u) return as_type<float>(sign);
    if (e == 255u)
        return (bits & 0x7fffffu) ? as_type<float>((bits & 0xffffe000u) | 0x400000u) : x;
    if (e > 142u) return as_type<float>(sign | 0x477fe000u);
    uint discard = 13u + (113u - min(e, 113u));
    return as_type<float>(bits & (0xffffffffu << discard));
}

fragment float4 modulate(Varyings v [[stage_in]], constant float4& control [[buffer(0)]],
                         texture2d<float> image [[texture(0)]]) {
    #pragma clang fp contract(off)
    constexpr sampler nearestSampler(coord::normalized, address::clamp_to_edge, filter::nearest);
    float4 c = image.sample(nearestSampler, v.uv.xy * v.uv.zw) * v.tint;
    if (control.w != 1.0f) c.rgb = saturate(control.w * (c.rgb - 0.25f) + 0.25f);
    if (control.y != 1.0f)
        c.rgb = float3(encode_channel(c.r, control.x), encode_channel(c.g, control.x),
                       encode_channel(c.b, control.x));
    c.a += control.z * (1.0f - 2.0f * c.a);
    return float4(export_channel(c.r), export_channel(c.g), export_channel(c.b), export_channel(c.a));
}

fragment float4 coverage_mask(Varyings v [[stage_in]], constant float4& control [[buffer(0)]],
                              constant float4* params [[buffer(1)]], texture2d<float> image [[texture(0)]],
                              sampler filtering [[sampler(0)]]) {
    #pragma clang fp contract(off)
    float2 uv = v.uv.xy * v.uv.zw;
    float3 texel = image.sample(filtering, uv).rgb;
    float4 p = params[0];
    float4 tint = params[1];
    float coverage;
    float3 c;
    if (tint.w == 2.0f) {
        // V_SIN_F32 consumes turns. Retain the guest's phase, conversion
        // and log floor before scaling the larger of the red/green masks.
        float turns = (6.2831854820251465f * uv.x + 4.71238899230957f) * 0.15915493667125702f;
        float wave = fma(sinpi(2.0f * turns), 0.5f, 0.5f);
        float power = exp2(p.x * log2(max(1.0e-6f, wave)));
        coverage = max(texel.r, texel.g) * ((1.0f - p.y) * power + p.y);
        float3 base = params[3].rgb;
        float3 first = texel.b * (params[2].rgb - base) + base;
        c = v.tint.rgb * max(float3(0), first + (params[4].rgb - first) * texel.r);
    } else {
        float mid = p.z + 0.5f * (p.y - p.z);
        float lo = p.x - mid;
        float denominator = (p.x + mid) + lo;
        coverage = tint.w != 0 ? (texel.r + lo) * (1.0f / denominator)
                               : (uv.y <= p.w ? texel.r : (texel.r + lo) / denominator);
        c = v.tint.rgb * max(tint.rgb, float3(0));
    }
    if (control.w != 1.0f) c = saturate(control.w * (c - 0.25f) + 0.25f);
    if (control.y != 1.0f)
        c = float3(encode_channel(c.r, control.x), encode_channel(c.g, control.x),
                   encode_channel(c.b, control.x));
    return float4(export_channel(c.r), export_channel(c.g), export_channel(c.b),
                  export_channel(saturate(coverage) * v.tint.a));
}
)msl";

struct Pipeline {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> state, maskState;
    id<MTLSamplerState> filtering;

    Pipeline() {
        require(device && device.hasUnifiedMemory, "indexed_uma_unavailable");
        queue = [device newCommandQueue];
        require(queue != nil, "indexed_queue_unavailable");
        auto options = [MTLCompileOptions new];
        if (@available(macOS 15.0, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
        else options.fastMathEnabled = NO;
#endif
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source]
                                            options:options error:nil];
        require(library != nil, "indexed_shader_compile_failed");
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"transform_vertex"];
        desc.fragmentFunction = [library newFunctionWithName:@"modulate"];
        require(desc.vertexFunction && desc.fragmentFunction, "indexed_shader_missing");
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        configure_blend(desc.colorAttachments[0], BlendMode::source_over);
        state = [device newRenderPipelineStateWithDescriptor:desc error:nil];
        require(state != nil, "indexed_pipeline_unavailable");
        desc.fragmentFunction = [library newFunctionWithName:@"coverage_mask"];
        require(desc.fragmentFunction != nil, "indexed_mask_shader_missing");
        desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOneMinusDestinationAlpha;
        desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        maskState = [device newRenderPipelineStateWithDescriptor:desc error:nil];
        auto sampler = [MTLSamplerDescriptor new];
        sampler.sAddressMode = sampler.tAddressMode = MTLSamplerAddressModeRepeat;
        sampler.magFilter = sampler.minFilter = MTLSamplerMinMagFilterLinear;
        sampler.mipFilter = MTLSamplerMipFilterNearest;
        sampler.maxAnisotropy = 8;
        sampler.lodMaxClamp = 4095.f/256.f;
        filtering = [device newSamplerStateWithDescriptor:sampler];
        require(maskState && filtering, "indexed_mask_pipeline_unavailable");
    }

    id<MTLTexture> texture(MTLPixelFormat format, NSUInteger width, NSUInteger height,
                           MTLTextureUsage usage) const {
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                      width:width height:height mipmapped:format == MTLPixelFormatBGRA8Unorm_sRGB];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = usage;
        auto image = [device newTextureWithDescriptor:desc];
        require(image != nil, "indexed_texture_unavailable");
        return image;
    }

    void render(id<MTLTexture> target, const ScopedIndexedDraw& draw, bool first) const {
        auto indices = [device newBufferWithBytes:draw.indices.data() length:draw.indices.size_bytes()
                                          options:MTLResourceStorageModeShared];
        auto vertices = [device newBufferWithBytes:draw.vertices.data() length:draw.vertices.size()
                                           options:MTLResourceStorageModeShared];
        require(indices && vertices, "indexed_buffer_unavailable");
        const bool mask = !draw.coverage.empty();
        const unsigned imageWidth = draw.coverage.size() == 144 ? 128 : 512;
        const unsigned imageHeight = draw.coverage.size() == 96 ? 256 : imageWidth;
        auto image = mask ? texture(MTLPixelFormatBGRA8Unorm_sRGB, imageWidth, imageHeight, MTLTextureUsageShaderRead)
                          : texture(MTLPixelFormatRGBA8Unorm, 1, 1, MTLTextureUsageShaderRead);
        if (mask) {
            for (unsigned level = 0; level < image.mipmapLevelCount; ++level) {
                auto bytes = scoped_mip_level(draw.rgba, level);
                const auto edge = imageWidth >> level;
                [image replaceRegion:MTLRegionMake2D(0, 0, edge, std::max(1u, imageHeight >> level)) mipmapLevel:level
                           withBytes:bytes.data() bytesPerRow:4*edge];
            }
        } else {
            [image replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0
                       withBytes:draw.rgba.data() bytesPerRow:4];
        }
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto color = pass.colorAttachments[0];
        color.texture = target;
        color.loadAction = first ? MTLLoadActionClear : MTLLoadActionLoad;
        color.clearColor = MTLClearColorMake(0, 0, 0, 0);
        color.storeAction = MTLStoreActionStore;
        auto command = [queue commandBuffer];
        auto encoder = [command renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, "indexed_encoder_unavailable");
        [encoder setRenderPipelineState:(mask ? maskState : state)];
        if (mask) {
            [encoder setFragmentSamplerState:filtering atIndex:0];
            const auto params = mask_parameters(draw.coverage);
            [encoder setFragmentBytes:&params length:sizeof(params) atIndex:1];
        }
        [encoder setViewport:MTLViewport{0, 0, double(target.width), double(target.height), 0, 1}];
        [encoder setScissorRect:MTLScissorRect{0, 0, target.width, target.height}];
        [encoder setCullMode:MTLCullModeNone];
        [encoder setVertexBuffer:vertices offset:0 atIndex:0];
        [encoder setVertexBytes:draw.matrix.data() length:draw.matrix.size() atIndex:1];
        [encoder setFragmentBytes:draw.controls.data() length:draw.controls.size() atIndex:0];
        [encoder setFragmentTexture:image atIndex:0];
        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:draw.indices.size()
                             indexType:MTLIndexTypeUInt32 indexBuffer:indices indexBufferOffset:0];
        [encoder endEncoding];
        [command commit];
        [command waitUntilCompleted];
        require(command.status == MTLCommandBufferStatusCompleted, "indexed_draw_failed");
    }
};
}

void retain_indexed_scanout(IndexedPresentation& display, std::span<const uint8_t> bgra) {
    require(display.width && display.height && display.width <= 16384 && display.height <= 16384 &&
            bgra.size() == size_t(display.width)*display.height*4,"invalid_indexed_scanout");
    @autoreleasepool {
        @try {
            auto device = MTLCreateSystemDefaultDevice();
            require(device.hasUnifiedMemory,"indexed_unified_memory_required");
            auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                width:display.width height:display.height mipmapped:NO];
            desc.storageMode = MTLStorageModeShared;
            desc.usage = MTLTextureUsageShaderRead;
            auto texture = [device newTextureWithDescriptor:desc];
            require(texture != nil,"indexed_texture_unavailable");
            [texture replaceRegion:MTLRegionMake2D(0,0,display.width,display.height) mipmapLevel:0
                withBytes:bgra.data() bytesPerRow:size_t(display.width)*4];
            retain_indexed_texture(display,display.address,texture);
        } @catch (NSException*) {
            throw std::runtime_error("indexed_metal_exception");
        }
    }
}

std::vector<uint8_t> render_scoped_indexed(uint32_t width, uint32_t height,
                                          std::span<const ScopedIndexedDraw> draws,
                                          IndexedPresentation* display) {
    validate(width, height, draws);
    @autoreleasepool {
        @try {
            static const Pipeline pipeline;
            MTLTextureUsage usage = MTLTextureUsageRenderTarget;
            if (display) usage |= MTLTextureUsageShaderRead;
            auto target = pipeline.texture(MTLPixelFormatBGRA8Unorm, width, height, usage);
            std::vector<uint8_t> pixels(size_t(width) * height * 4);
            for (size_t i = 0; i < draws.size(); ++i) @autoreleasepool {
                pipeline.render(target, draws[i], i == 0);
                if (!i || i + 1 == draws.size())
                    [target getBytes:pixels.data() bytesPerRow:width * 4
                          fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];
                // A transparent clear is a coverage sentinel, never a substitute for guest input.
                if (!i) for (size_t a = 3; a < pixels.size(); a += 4)
                    require(pixels[a] == 255, "incomplete_indexed_coverage");
            }
            if (display) retain_indexed_texture(*display,display->address,target);
            return pixels;
        } @catch (NSException*) {
            throw std::runtime_error("indexed_metal_exception");
        }
    }
}
}
