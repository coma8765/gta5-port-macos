#import <Metal/Metal.h>
#include "pixel_renderer.hpp"
#include "gpu/shader/pixel.hpp"
#include "gpu/shader/interpolation_msl.hpp"
#include "gpu/shader/masked_msl.hpp"
#include "gpu/shader/vertex.hpp"
#include "gpu/shader/attribute.hpp"

#include <algorithm>
#include <iostream>

using namespace ps5::gpu;

namespace {
constexpr auto control_vertex = R"(
vertex PixelInput triangle(uint id [[vertex_id]]) {
    constexpr float2 corners[] = {float2(0,0), float2(1,0), float2(0,1)};
    float2 uv = corners[id];
    return {float4(uv * float2(2, -2) + float2(-1, 1), 0, 1), uv};
}
)";

void validate_bindings(const InterpolationProgram& program, std::span<const Word> code) {
    if (program.m0_sgpr() != 12 || program.resource_sgpr() != 0 || program.sampler_sgpr() != 8) {
        Error e{"unsupported_interpolation_bindings",
                program.m0_sgpr() != 12 ? 1 : program.sample_offset()};
        e.at_word("fragment", code);
        throw e;
    }
}

std::string interpolated_source(std::span<const Word> code) {
    // The two accepted schedules have distinct S_INST_PREFETCH words.
    // Select once and validate the entire program, including both masked
    // exits. The cache owns every word, including the RGB constants.
    std::string source;
    if (!code.empty() && code.front() == 0xbfa00002) {
        const auto masked = decode_masked(code);
        validate_bindings(masked.products(), code);
        source = emit_masked(masked);
    } else {
        const auto program = decode_interpolation(code);
        validate_bindings(program, code);
        source = emit_interpolation(program);
    }
    // Address words individually. A struct containing float4 would pad
    // the stride to 32 bytes, reading past the final packed record.
    return source + R"(
vertex Interpolated triangle(uint id [[vertex_id]], device const uint* records [[buffer(0)]]) {
    device const uint* p = records + id * 7;
    float4 clip = as_type<float4>(uint4(p[0], p[1], p[2], p[3]));
    float2 uv = as_type<float2>(uint2(p[4], p[5]));
    float4 color = float4(as_type<uchar4>(p[6])) / 255.0f;
    return {clip, color, float4(uv, 0, 0)};
}
)";
}

int fail(const char* stage, NSError* error = nil) {
    std::cerr << stage << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

void validate(const ImageView& v) {
    if (!v.width || !v.height || v.width > 16384 || v.height > 16384 ||
        v.row_bytes < v.width * 4 || v.row_bytes > 16384 * 4 || v.row_bytes % 4 ||
        v.bytes.size() != std::size_t(v.row_bytes) * v.height)
        throw Error{"invalid_image_view", 0, v.address, v.bytes.size(), "resource"};
}

id<MTLTexture> upload(id<MTLDevice> device, const ImageView& view, MTLTextureUsage usage) {
    auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                    width:view.width height:view.height mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = usage;
    auto texture = [device newTextureWithDescriptor:d];
    [texture replaceRegion:MTLRegionMake2D(0, 0, view.width, view.height)
              mipmapLevel:0 withBytes:view.bytes.data() bytesPerRow:view.row_bytes];
    return texture;
}
}

struct PixelRenderer::Resources {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLSamplerState> sampler;

    // An empty guest vertex key denotes one of two generated stages.
    // Match the mode as well as both guest programs exactly.
    // Invocation data and addresses never become compilation inputs.
    struct Variant {
        Mode mode;
        std::vector<Word> code, vertex;
        id<MTLLibrary> library;
        id<MTLRenderPipelineState> pipeline[2]{};
    };
    std::array<Variant, 4> variants{};
    unsigned translations{}, pipelines{};

    int prepare(Mode mode, std::span<const Word> code, std::span<const Word> vertex,
                bool blend, Variant*& result) {
        for (auto& v : variants) {
            if (v.library && v.mode == mode && std::ranges::equal(v.code, code) &&
                std::ranges::equal(v.vertex, vertex)) {
                result = &v;
                break;
            }
        }
        Variant candidate{};
        if (!result) {
            // Decode before touching Metal, and retain owned code on success.
            candidate.mode = mode;
            std::string source;
            if (mode == Mode::interpolated) {
                source = interpolated_source(code);
            } else if (vertex.empty()) {
                source = emit_pixel(decode_pixel(code)) + control_vertex;
            } else {
                source = emit_pixel(decode_pixel(code));
                // The first opcode selects the decoder. Validate the full
                // program even when its data extent matches another ABI.
                if (is_attribute(vertex)) source += emit_attribute(decode_attribute(vertex));
                else source += emit_vertex(decode_vertex(vertex));
                candidate.vertex.assign(vertex.begin(), vertex.end());
            }
            candidate.code.assign(code.begin(), code.end());
            if (!device) device = MTLCreateSystemDefaultDevice();
            if (!device) return 77;
            if (!queue) queue = [device newCommandQueue];
            if (!sampler) sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
            if (!queue || !sampler) return fail("pixel_resources");
            auto options = [MTLCompileOptions new];
            if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
            else options.fastMathEnabled = NO;
#endif
            NSError* error = nil;
            candidate.library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                                   options:options error:&error];
            if (!candidate.library) return fail("pixel_compile ", error);
        }
        auto& variant = result ? *result : candidate;
        if (variant.pipeline[blend]) return 0;
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [variant.library newFunctionWithName:@"triangle"];
        desc.fragmentFunction = [variant.library newFunctionWithName:@"pixel_main"];
        auto color = desc.colorAttachments[0];
        color.pixelFormat = MTLPixelFormatRGBA8Unorm;
        color.blendingEnabled = blend;
        color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        color.sourceAlphaBlendFactor = MTLBlendFactorOne;
        color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        NSError* error = nil;
        variant.pipeline[blend] = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!variant.pipeline[blend]) return fail("pixel_pipeline ", error);
        ++pipelines;
        if (!result) {
            // FIFO replacement after successful compilation. The prior draw
            // has completed, so no evicted pipeline is still in flight.
            result = &variants[translations % variants.size()];
            *result = std::move(candidate);
            ++translations;
        }
        return 0;
    }
};

PixelRenderer::PixelRenderer() : resources(std::make_unique<Resources>()) {}
PixelRenderer::~PixelRenderer() = default;
unsigned PixelRenderer::pipelines() const { return resources->pipelines; }
unsigned PixelRenderer::translations() const { return resources->translations; }

int PixelRenderer::draw(std::span<const Word> code, const ImageView& texture,
                        const ImageView& target, const RasterState& state, std::vector<uint8_t>& out,
                        std::span<const Word> vertex, std::span<const uint8_t> vertices) {
    validate_raster(state, target.width, target.height, 0);
    if (vertex.empty() && state.vertex_count != 3) throw Error{"unsupported_draw", 0};
    const bool typed = is_attribute(vertex);
    const auto record_size = typed ? AttributeProgram::record_bytes : VertexFetch::words * sizeof(Word);
    const auto bytes = vertex.empty() ? 0 : state.vertex_count * record_size;
    const bool valid_range = typed ? typed_vertex_range(state.vertex_count, state.first_vertex)
                                   : state.first_vertex == 0 && (state.vertex_count == 3 || state.vertex_count == 6);
    if (!valid_range || vertices.size() != bytes)
        throw Error{"invalid_vertex_buffer", 0, 0, vertices.size(), "resource"};
    return encode(Mode::pixel, code, texture, target, state, out, vertex, vertices);
}

int PixelRenderer::draw_interpolated(std::span<const Word> code, const ImageView& texture,
                                     const ImageView& target, const RasterState& state,
                                     std::vector<uint8_t>& out, std::span<const uint8_t> vertices) {
    validate_raster(state, target.width, target.height, 0);
    if (state.first_vertex || (state.vertex_count != 3 && state.vertex_count != 6))
        throw Error{"unsupported_draw", 0};
    if (vertices.size() != state.vertex_count * 28)
        throw Error{"invalid_vertex_buffer", 0, 0, vertices.size(), "resource"};
    return encode(Mode::interpolated, code, texture, target, state, out, {}, vertices);
}

int PixelRenderer::encode(Mode mode, std::span<const Word> code, const ImageView& texture,
                          const ImageView& target, const RasterState& state, std::vector<uint8_t>& out,
                          std::span<const Word> vertex, std::span<const uint8_t> vertices) {
    validate(texture);
    validate(target);
    @autoreleasepool {
        auto& r = *resources;
        Resources::Variant* variant = nullptr;
        if (int rc = r.prepare(mode, code, vertex, state.source_over, variant)) return rc;
        auto src = upload(r.device, texture, MTLTextureUsageShaderRead);
        auto dst = upload(r.device, target, MTLTextureUsageRenderTarget);
        if (!src || !dst) return fail("pixel_textures");
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto attachment = pass.colorAttachments[0];
        attachment.texture = dst;
        attachment.loadAction = MTLLoadActionLoad;
        attachment.storeAction = MTLStoreActionStore;
        auto commands = [r.queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return fail("pixel_encoder");
        [encoder setRenderPipelineState:variant->pipeline[state.source_over]];
        [encoder setViewport:MTLViewport{state.x, state.y, state.width, state.height, 0, 1}];
        [encoder setScissorRect:MTLScissorRect{state.left, state.top, state.scissor_width, state.scissor_height}];
        if (!vertices.empty())
            [encoder setVertexBytes:vertices.data() length:vertices.size() atIndex:VertexFetch::buffer_slot];
        [encoder setFragmentTexture:src atIndex:PixelSample::texture_slot];
        [encoder setFragmentSamplerState:r.sampler atIndex:PixelSample::sampler_slot];
        // The upload begins at the first selected record. Applying the
        // guest base again here would index past the packed vertex bytes.
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:state.vertex_count];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted)
            return fail("pixel_execution ", commands.error);

        std::vector<uint8_t> result(target.bytes.begin(), target.bytes.end());
        [dst getBytes:result.data() bytesPerRow:target.row_bytes
           fromRegion:MTLRegionMake2D(0, 0, target.width, target.height) mipmapLevel:0];
        out.swap(result);
        return 0;
    }
}
