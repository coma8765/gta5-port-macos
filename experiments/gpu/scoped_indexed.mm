#include "scoped_indexed.hpp"
#include "scoped_mip.hpp"
#include <cmath>
#include "gpu/metal/metal_blend.hpp"
#include "gpu/metal/ordered_passes.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <cstring>
#include <functional>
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
MaskParameters mask_parameters(const ScopedIndexedDraw& draw) {
    const auto bytes = draw.coverage;
    MaskParameters result;
    if (draw.variant == IndexedVariant::gradient) {
        // Two scalar x8 reads at 0x20 and 0x50. Fourth lanes and the
        // final two words are unused by the fragment program.
        std::memcpy(result.blue.data(), bytes.data() + 32, 12);
        std::memcpy(result.base.data(), bytes.data() + 48, 12);
        std::memcpy(result.red.data(), bytes.data() + 80, 12);
        std::memcpy(result.shape.data(), bytes.data() + 96, 8);
        result.tint[3] = 2;
    } else if (draw.variant == IndexedVariant::tint) {
        std::memcpy(result.shape.data(), bytes.data() + 40, 12);
        std::memcpy(result.tint.data(), bytes.data() + 16, 12);
        result.tint[3] = 1;
    } else {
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
        validate_indexed_bindings(draw);
        if (draw.variant == IndexedVariant::modulation) {
            float alpha_adjust;
            std::memcpy(&alpha_adjust, draw.controls.data() + 8, sizeof(alpha_adjust));
            require(std::isfinite(alpha_adjust), "invalid_indexed_alpha");
        }
        require(!draw.vertices.empty() && draw.vertices.size() % 40 == 0 &&
                !draw.indices.empty() && draw.indices.size() % 3 == 0, "invalid_indexed_inputs");
        if (indexed_binding_layout(draw.variant).coverage) {
            float effect;
            std::memcpy(&effect, draw.controls.data() + 16, 4);
            require(effect == 0, "unsupported_indexed_effect");
            const auto params = mask_parameters(draw);
            for (auto lanes : {params.shape, params.tint, params.blue, params.base, params.red})
                for (float f : lanes) require(std::isfinite(f), "invalid_indexed_mask");
            require((draw.variant == IndexedVariant::gradient || params.shape[0] > 0) &&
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
}

// An unknown destination is unobservable only with exact source alpha
// one under the verified source-over equations. Reject mask shaders and
// near-opaque values even when UNORM rounding would produce alpha 255.
void require_opaque_source(const ScopedIndexedDraw& draw) {
    // These two shaders use indexed_source_over, full RGBA writes and
    // one immutable 1x1 texel. The others can compute per-pixel coverage.
    require((draw.variant == IndexedVariant::modulation || draw.variant == IndexedVariant::interpolated) &&
            draw.rgba[3] == 255, "nonopaque_indexed_first_draw");
    if (draw.variant == IndexedVariant::modulation) {
        float adjustment;
        std::memcpy(&adjustment, draw.controls.data() + 8, sizeof(adjustment));
        require(adjustment == 0, "nonopaque_indexed_first_draw");
    }
    if (!draw.clip_space)
        for (auto index : draw.indices)
            require(draw.vertices[size_t(index)*40 + 35] == 255, "nonopaque_indexed_first_draw");
}

void require_full_coverage(std::span<const uint8_t> pixels) {
    for (size_t a = 3; a < pixels.size(); a += 4)
        require(pixels[a] == 255, "incomplete_indexed_coverage");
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

vertex Varyings clip_vertex(uint index [[vertex_id]],
                           device const Vertex* vertices [[buffer(0)]]) {
    return {float4(float2(vertices[index].position), 0, 1), float4(1), float4(vertices[index].uv)};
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

struct Pipeline : metal::ColorQueue {
    id<MTLRenderPipelineState> state, clipState, maskState, clipMaskState;
    id<MTLSamplerState> filtering;

    Pipeline() {
        prepare_queue();
        require(device && device.hasUnifiedMemory, "indexed_uma_unavailable");
        require(queue != nil, "indexed_queue_unavailable");
        auto options = [MTLCompileOptions new];
        if (@available(macOS 15.0, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
        else options.fastMathEnabled = NO;
#endif
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source]
                                            options:options error:nil];
        require(library != nil, "indexed_shader_compile_failed");
        auto pipeline = [&](NSString* vertex, NSString* fragment, Word blend) {
            auto desc = [MTLRenderPipelineDescriptor new];
            desc.vertexFunction = [library newFunctionWithName:vertex];
            desc.fragmentFunction = [library newFunctionWithName:fragment];
            require(desc.vertexFunction && desc.fragmentFunction, "indexed_shader_missing");
            desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            configure_blend(desc.colorAttachments[0], decode_blend_equations(blend, 0));
            auto result = [device newRenderPipelineStateWithDescriptor:desc error:nil];
            require(result != nil, "indexed_pipeline_unavailable");
            return result;
        };
        state = pipeline(@"transform_vertex", @"modulate", indexed_source_over);
        clipState = pipeline(@"clip_vertex", @"modulate", indexed_source_over);
        maskState = pipeline(@"transform_vertex", @"coverage_mask", 0x61070504);
        clipMaskState = pipeline(@"clip_vertex", @"coverage_mask", 0x61070504);
        auto sampler = [MTLSamplerDescriptor new];
        sampler.sAddressMode = sampler.tAddressMode = MTLSamplerAddressModeRepeat;
        sampler.magFilter = sampler.minFilter = MTLSamplerMinMagFilterLinear;
        sampler.mipFilter = MTLSamplerMipFilterNearest;
        sampler.maxAnisotropy = 8;
        sampler.lodMaxClamp = 4095.f/256.f;
        filtering = [device newSamplerStateWithDescriptor:sampler];
        require(filtering != nil, "indexed_sampler_unavailable");
    }

    void operator()(metal::OrderedPasses& passes, id<MTLTexture> target,
                    const ScopedIndexedDraw& draw, MTLLoadAction load) const {
        const auto layout = indexed_binding_layout(draw.variant);
        const bool mask = layout.coverage != 0;
        const auto pipeline = draw.clip_space ? (mask ? clipMaskState : clipState)
                                             : (mask ? maskState : state);
        auto image = metal::sampled_color8(device,
            mask ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm,
            layout.width, layout.height, mask, draw.rgba, scoped_mip_level);
        require(image != nil, "indexed_texture_unavailable");
        metal::Bindings bind;
        bind.vertex = {draw.matrix.data(), draw.matrix.size()};
        bind.fragments[0] = {draw.controls.data(), draw.controls.size()};
        // A single nearest-clamped texel and neutral controls reduce modulation
        // to the decoded sample/product and binary16 RTZ export.
        constexpr std::array<float,4> identity{1,1,0,1};
        if (draw.variant == IndexedVariant::interpolated) bind.fragments[0] = {identity.data(), sizeof(identity)};
        bind.images[0] = image;
        MaskParameters params;
        if (mask) {
            bind.sampler = filtering;
            params = mask_parameters(draw);
            bind.fragments[1] = {&params, sizeof(params)};
        }
        const RasterState raster{0, 0, double(target.width), double(target.height),
                                 0, 0, Word(target.width), Word(target.height),
                                 BlendMode::source_over, Word(draw.indices.size())};
        require(passes.draw({target, pipeline, load, raster, bind, draw.vertices, draw.indices}),
                "indexed_encoder_unavailable");
    }
};
}

std::unique_ptr<metal::OrderedRuns> prepare_indexed_runs(uint32_t width, uint32_t height,
                                                        std::span<const ScopedIndexedDraw> draws,
                                                        metal::InitialColor8 initial, bool require_overwrite) {
    validate(width, height, draws);
    if (require_overwrite) {
        // Clear alpha is a coverage sentinel, never a guest clear value.
        require(!initial, "invalid_indexed_overwrite");
        require_opaque_source(draws.front());
    }
    @autoreleasepool {
        @try {
            static const Pipeline pipeline;
            return metal::prepare_color_runs(pipeline.queue, MTLPixelFormatBGRA8Unorm,
                width, height, draws, std::cref(pipeline), initial,
                require_overwrite ? require_full_coverage : nullptr);
        } @catch (NSException*) {
            throw std::runtime_error("indexed_metal_exception");
        }
    }
}
}
