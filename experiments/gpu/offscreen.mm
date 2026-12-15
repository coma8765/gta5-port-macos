#import <Metal/Metal.h>
#include "compute_metal.hpp"
#include <chrono>
#include <iostream>

using namespace ps5::gpu;

static const char* reference_shader = R"(
#include <metal_stdlib>
using namespace metal;
struct Vertex { float4 position [[position]]; float2 uv; };
vertex Vertex triangle(uint id [[vertex_id]], constant float4* vertices [[buffer(0)]]) {
    float4 v = vertices[id];
    return {float4(v.xy, 0, 1), v.zw};
}
fragment float4 textured(Vertex in [[stage_in]], texture2d<float> tex [[texture(0)]],
                         constant float& gain [[buffer(0)]],
                         constant uint& op [[buffer(1)]]) {
    constexpr sampler nearest(coord::normalized, filter::nearest);
    float4 color = tex.sample(nearest, in.uv);
    switch (op) {
        case 0: break;
        case 1: color.rgb = color.bgr; break;
        case 2: color.rgb = 1.0f - color.rgb; break;
    }
    return float4(color.rgb * gain, color.a);
}
)";

static int failure(const char* stage, NSError* error = nil) {
    std::cerr << stage << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

struct MetalRenderer::Resources {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLTexture> tex, target;
    // A session fixes the device, translator, layout and RGBA8 format.
    // Only six UV bits affect MSL. Gain, RGB operation and resources are
    // dynamic. Each compiled library can supply either blend pipeline.
    struct Variant {
        id<MTLLibrary> library;
        id<MTLRenderPipelineState> pipelines[2]{};
    };
    std::array<Variant, 64> variants{};
    Path path;
    unsigned translations{}, pipelines{};
    Address address{};
    std::array<uint8_t, 16> pixels{};
    unsigned uploads{};
    double compile_ms{}, draw_ms{};

    explicit Resources(Path path) : path(path) {}

    int initialize() {
        if (!device) device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::cerr << "no_metal_device\n";
            return 77;
        }
        auto makeTexture = [&](unsigned size, MTLTextureUsage usage) {
            auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                width:size height:size mipmapped:NO];
            d.storageMode = MTLStorageModeShared;
            d.usage = usage;
            return [device newTextureWithDescriptor:d];
        };
        if (!tex) tex = makeTexture(2, MTLTextureUsageShaderRead);
        if (!target) target = makeTexture(readback_side, MTLTextureUsageRenderTarget);
        if (!queue) queue = [device newCommandQueue];
        if (!tex || !target || !queue) return failure("metal_resources");

        return 0;
    }

    int prepare(const PairProgram& program, bool blend, id<MTLRenderPipelineState> __strong& pipeline) {
        unsigned key = 0;
        if (path == Path::translated)
            for (auto uv : program.vertex)
                key = (key << 2) | (uv.u << 1) | uv.v;
        auto& variant = variants[key];
        pipeline = variant.pipelines[blend];
        if (pipeline) return 0;
        auto start = std::chrono::steady_clock::now();
        NSError* error = nil;
        auto& library = variant.library;
        if (!library) {
            const std::string source = path == Path::translated ? emit_msl(program) : reference_shader;
            auto options = [MTLCompileOptions new];
            if (@available(macOS 15.0, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
            else options.fastMathEnabled = NO;
#endif
            library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                           options:options error:&error];
            if (!library) return failure("shader_compile ", error);
            if (path == Path::translated) ++translations;
        }
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"triangle"];
        desc.fragmentFunction = [library newFunctionWithName:@"textured"];
        auto color = desc.colorAttachments[0];
        color.pixelFormat = MTLPixelFormatRGBA8Unorm;
        color.blendingEnabled = blend;
        color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        color.sourceAlphaBlendFactor = MTLBlendFactorOne;
        color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        compile_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (!pipeline) return failure("pipeline ", error);
        variant.pipelines[blend] = pipeline;
        ++pipelines;
        return 0;
    }

    MTLRenderPassDescriptor* render_pass(const Triangle& state, id<MTLTexture> destination) {
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto attachment = pass.colorAttachments[0];
        attachment.texture = destination;
        attachment.storeAction = MTLStoreActionStore;
        auto channel = [&](int shift) { return ((state.clear_rgba >> shift) & 255) / 255.0; };
        attachment.clearColor = MTLClearColorMake(channel(0), channel(8), channel(16), channel(24));
        return pass;
    }

    void draw(id<MTLRenderCommandEncoder> encoder, id<MTLRenderPipelineState> pipeline,
              const ShaderPair& pair, const PairProgram& program, id<MTLTexture> texture) {
        [encoder setRenderPipelineState:pipeline];
        if (path == Path::reference)
            [encoder setVertexBytes:pair.vertices.data() length:sizeof(pair.vertices) atIndex:0];
        [encoder setFragmentTexture:texture atIndex:SampleUV::texture_slot];
        const auto& rgb = program.fragment.rgb;
        [encoder setFragmentBytes:&rgb.gain length:sizeof(rgb.gain) atIndex:ScaleRGB::gain_buffer];
        [encoder setFragmentBytes:&rgb.operation length:sizeof(rgb.operation)
                          atIndex:ScaleRGB::operation_buffer];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:pair.vertices.size()];
    }
};

unsigned MetalRenderer::translations() const { return resources->translations; }
double MetalRenderer::draw_ms() const { return resources->draw_ms; }
MetalRenderer::MetalRenderer(Path path) : resources(std::make_unique<Resources>(path)) {}
MetalRenderer::~MetalRenderer() = default;
double MetalRenderer::compile_ms() const { return resources->compile_ms; }
std::string MetalRenderer::device_name() const {
    return resources->device ? resources->device.name.UTF8String : "";
}
unsigned MetalRenderer::uploads() const { return resources->uploads; }
unsigned MetalRenderer::pipelines() const {
    return resources->pipelines;
}

int MetalRenderer::render(const Triangle& state, const ShaderPair& pair,
                          Readback& clear, Readback& frame) {
    @autoreleasepool {
        if (state.count != pair.vertices.size() || !state.fence) return failure("invalid_draw");
        constexpr unsigned side = readback_side;
        auto& r = *resources;
        id<MTLRenderPipelineState> pipeline;
        const auto program = lower_pair(pair);
        if (int rc = r.initialize()) return rc;
        if (int rc = r.prepare(program, state.source_over, pipeline)) return rc;
        auto start = std::chrono::steady_clock::now();
        auto event = [r.device newSharedEvent];
        if (!event) return failure("metal_event");
        if (!r.uploads || state.texture_address != r.address || state.texture != r.pixels) {
            [r.tex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0
                       withBytes:state.texture.data() bytesPerRow:8];
            r.address = state.texture_address;
            r.pixels = state.texture;
            ++r.uploads;
        }

        auto pass = r.render_pass(state, r.target);
        for (bool draw : {false, true}) {
            pass.colorAttachments[0].loadAction = draw ? MTLLoadActionLoad : MTLLoadActionClear;
            auto buffer = [r.queue commandBuffer];
            auto encoder = [buffer renderCommandEncoderWithDescriptor:pass];
            if (!encoder) return failure("metal_encoder");
            if (draw) {
                r.draw(encoder, pipeline, pair, program, r.tex);
            }
            [encoder endEncoding];
            if (draw) [buffer encodeSignalEvent:event value:state.fence];
            [buffer commit];
            [buffer waitUntilCompleted];
            if (buffer.status != MTLCommandBufferStatusCompleted)
                return failure("metal_execution ", buffer.error);
            if (event.signaledValue != (draw ? state.fence : 0)) return failure("fence_order");
            [r.target getBytes:(draw ? frame : clear).data() bytesPerRow:side*4
                  fromRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0];
        }
        r.draw_ms += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        return 0;
    }
}

int MixedEncoder::draw(MetalRenderer& renderer, id<MTLCommandBuffer> commands,
                       const MixedDraw& work, id<MTLTexture> input, id<MTLTexture> target) {
    auto& r = *renderer.resources;
    r.device = commands.device;
    const auto program = lower_pair(work.pair);
    id<MTLRenderPipelineState> pipeline;
    if (int rc = r.prepare(program, work.triangle.source_over, pipeline)) return rc;
    auto pass = r.render_pass(work.triangle, target);
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return failure("mixed_render_encoder");
    r.draw(encoder, pipeline, work.pair, program, input);
    [encoder endEncoding];
    return 0;
}
