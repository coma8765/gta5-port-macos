#include "scoped_constant_pixel.hpp"
#include "gpu/metal/ordered_passes.hpp"
#include "../gpu/realtime_tiled_readback.hpp"

#include <cmath>

namespace ps5::runtime::live_profile {
namespace {
// The verified quad covers the complete viewport. Its Y inversion cancels
// the negative viewport scale, so nearest sampling uses the pixel index.
// Export packed bits to an integer attachment to avoid half flushing and
// the render target's implicit round-to-nearest conversion.
constexpr char source[] = R"metal(
#include <metal_stdlib>
using namespace metal;

vertex float4 feedback_vertex(uint i [[vertex_id]]) {
    return float4(i == 1 ? 3.f : -1.f, i == 2 ? 3.f : -1.f, 0.f, 1.f);
}

uint channel(uint h, float bias) {
    uint e = (h >> 10) & 31u;
    // DX10 clamp maps NaN and negative infinity to zero after the add.
    if (e == 31u) return h == 0x7c00u ? 0x3c00u : 0u;
    uint sig = (h & 1023u) | (e ? 1024u : 0u);
    float sample = ldexp(float(sig), int(max(1u, e)) - 25);
    float sum = ((h & 0x8000u) ? -sample : sample) + bias;
    if (sum <= 0.f) return 0u;
    if (sum >= 1.f) return 0x3c00u;
    // V_CVT_PKRTZ_F16_F32, restricted to positive values below one.
    uint bits = as_type<uint>(sum);
    uint exponent = bits >> 23;
    uint fraction = bits & 0x7fffffu;
    if (exponent >= 113u) return ((exponent - 112u) << 10) | (fraction >> 13);
    if (exponent >= 103u) return (fraction | 0x800000u) >> (126u - exponent);
    return 0u;
}

struct Parameters { float2 addends; uint2 base_size, first_size, second_size; };

uint tiled_offset(uint2 xy, uint width, constant ushort* offsets) {
    uint tile = (xy.y >> 7) * ((width + 127u) >> 7) + (xy.x >> 7);
    uint block = (xy.y & 127u) * 32u + ((xy.x & 127u) >> 2);
    return tile * 65536u + offsets[block] + (xy.x & 3u) * 4u;
}

// floor((pixel + 0.5) * mask_extent / output_extent), with exact
// integer products for the validated 14-bit dimension fields.
uint mask_offset(uint2 xy, uint2 size, uint2 base_size, uint at, constant ushort* offsets) {
    if (all(size == 1u)) return 0;
    if (all(size == base_size)) return at;
    uint2 texel = ((2u * xy + 1u) * size) / (2u * base_size);
    return tiled_offset(texel, size.x, offsets);
}

fragment uint feedback_fragment(float4 position [[position]],
        device const uint* base [[buffer(0)]],
        device const uchar* first [[buffer(1)]],
        device const uchar* second [[buffer(2)]],
        constant ushort* offsets [[buffer(3)]],
        constant Parameters& p [[buffer(4)]]) {
    uint2 xy = uint2(position.xy);
    uint at = tiled_offset(xy, p.base_size.x, offsets);
    uint packed = base[at >> 2];
    uint a = mask_offset(xy, p.first_size, p.base_size, at, offsets);
    uint b = mask_offset(xy, p.second_size, p.base_size, at, offsets);
    float r = first[a] >= 128 ? p.addends.x : 0.f;
    float g = second[b] >= 128 ? p.addends.y : 0.f;
    return channel(packed & 65535u, r) | (channel(packed >> 16, g) << 16);
}
)metal";

struct FeedbackPipeline : gpu::metal::ColorQueue {
    id<MTLRenderPipelineState> pipeline;
    id<MTLBuffer> offsets;

    FeedbackPipeline() {
        prepare_queue();
        if (!device.hasUnifiedMemory) throw std::runtime_error("feedback_uma_unavailable");
        if (!queue) throw std::runtime_error("feedback_queue_unavailable");
        auto options = [MTLCompileOptions new];
        if (@available(macOS 15.0, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
        else options.fastMathEnabled = NO;
#endif
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source]
                                            options:options error:nil];
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"feedback_vertex"];
        desc.fragmentFunction = [library newFunctionWithName:@"feedback_fragment"];
        if (!desc.vertexFunction || !desc.fragmentFunction)
            throw std::runtime_error("feedback_shader_compile_failed");
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
        pipeline = [device newRenderPipelineStateWithDescriptor:desc error:nil];
        const auto& table = gpu::realtime_detail::tile_offsets<4,128>();
        offsets = [device newBufferWithBytes:table.data() length:sizeof(table)
                                     options:MTLResourceStorageModeShared];
        if (!pipeline || !offsets) throw std::runtime_error("feedback_pipeline_unavailable");
    }

    id<MTLBuffer> upload(std::span<const uint8_t> bytes) const {
        auto buffer = [device newBufferWithBytes:bytes.data() length:bytes.size()
                                         options:MTLResourceStorageModeShared];
        if (!buffer) throw std::runtime_error("feedback_buffer_unavailable");
        return buffer;
    }
};

const FeedbackPipeline& pipeline() {
    static const FeedbackPipeline instance;
    return instance;
}
}

std::unique_ptr<gpu::metal::OrderedRuns> prepare_feedback_runs(const FeedbackDraw& draw) {
    const auto& [surface, tiled, mask1, mask2, addends, ps_resource1] = draw;
    validate_feedback_image(surface, tiled.size());
    auto valid_mask = [](const FeedbackMaskView& view) {
        const auto [width,height] = view.extent;
        const auto bytes = view.data.size();
        if (width == 1 && height == 1 && (bytes == 4 || bytes == 256)) return true;
        return width && height && width <= 16384 && height <= 16384 && bytes <= feedback_max_bytes &&
               bytes == size_t((width+127)/128) * ((height+127)/128) * 65536;
    };
    if (!(ps_resource1 & (1u << 21)) ||
        !valid_mask(mask1) || !valid_mask(mask2) ||
        !std::isfinite(addends[0]) || !std::isfinite(addends[1]))
        throw std::runtime_error("unsupported_feedback_inputs");
    @autoreleasepool {
        @try {
            const auto& p = pipeline();
            return gpu::metal::prepare_color_runs(p.queue, MTLPixelFormatR32Uint,
                surface.width, surface.height, std::span(&draw,1),
                [](gpu::metal::OrderedPasses& passes, id<MTLTexture> target,
                   const FeedbackDraw& d, MTLLoadAction load) {
                    const auto& p = pipeline();
                    struct Parameters { std::array<float,2> addends; FeedbackExtent base, first, second; };
                    static_assert(sizeof(Parameters) == 32);
                    const Parameters uniforms{d.addends, {d.surface.width,d.surface.height},
                                              d.first.extent, d.second.extent};
                    auto encoder = passes.begin(target, false, MTLClearColorMake(0,0,0,0));
                    if (!encoder || load != MTLLoadActionClear)
                        throw std::runtime_error("feedback_encoder_unavailable");
                    [encoder setRenderPipelineState:p.pipeline];
                    [encoder setFragmentBuffer:p.upload(d.tiled) offset:0 atIndex:0];
                    [encoder setFragmentBuffer:p.upload(d.first.data) offset:0 atIndex:1];
                    [encoder setFragmentBuffer:p.upload(d.second.data) offset:0 atIndex:2];
                    [encoder setFragmentBuffer:p.offsets offset:0 atIndex:3];
                    [encoder setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:4];
                    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                }, std::nullopt);
        } @catch (NSException*) {
            throw std::runtime_error("feedback_metal_exception");
        }
    }
}

// The dispatch must consume the journal's latest linear version. Dense
// validation proves that the shared swizzle kernel never needs padding.
std::vector<uint8_t> feedback_tile(gpu::TiledSurface surface, std::span<const uint8_t> linear) {
    validate_feedback_image(surface, linear.size());
    @autoreleasepool {
        @try {
            const auto& p = pipeline();
            static auto swizzle = [] {
                gpu::RealtimeTiledReadback copy{};
                if (!copy.prepare(pipeline().device)) throw std::runtime_error("feedback_copy_pipeline");
                return copy;
            }();
            auto commands = [p.queue commandBuffer];
            auto input = p.upload(linear);
            auto output = [p.device newBufferWithLength:surface.size options:MTLResourceStorageModeShared];
            if (!commands || !output || !swizzle.encode(p.device, commands, surface, input, 0, input, output))
                throw std::runtime_error("feedback_copy_encoder");
            if (!gpu::metal::complete(commands)) throw std::runtime_error("feedback_copy_execution");
            auto data = static_cast<const uint8_t*>(output.contents);
            return {data, data + surface.size};
        } @catch (NSException*) {
            throw std::runtime_error("feedback_metal_exception");
        }
    }
}
}
