#include "batch_renderer.hpp"
#include "metal_blend.hpp"
#include "gpu/shader/masked_msl.hpp"
#include "gpu/shader/modulation_msl.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <numbers>
#include <set>

using namespace ps5::gpu;

namespace {
constexpr size_t max_images = 64, max_draws = 128, max_variants = 16;
constexpr size_t budget = 128 * 1024 * 1024;

int fail(const char* message, NSError* error = nil) {
    std::cerr << message << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

struct Key {
    PrimitiveRoute route;
    std::vector<Word> vertex, fragment;
    auto operator<=>(const Key&) const = default;
};

std::string translate(const Key& key) {
    const auto vertex = decode_primitive(key.vertex);
    const auto stage = emit_primitive(vertex, key.route);
    if (key.route == PrimitiveRoute::interpolated) {
        const auto masked = decode_masked(key.fragment);
        const auto& p = masked.products();
        if (p.m0_sgpr() != 12 || p.resource_sgpr() != 0 || p.sampler_sgpr() != 8)
            throw Error{"unsupported_mask_bindings", p.sample_offset(), 0, 0, "fragment"};
        return emit_masked(masked) + stage;
    }
    const auto p = decode_modulation(key.fragment);
    if (p.m0_sgpr() != 20 || p.resource_sgpr() != 0 || p.sampler_sgpr() != 8 ||
        p.parameters().resource_sgpr != 16 || p.parameters().byte_offset != 0 ||
        p.phase().resource_sgpr != 12 || p.phase().byte_offset != 0x570)
        throw Error{"unsupported_modulation_bindings", p.sample_offset(), 0, 0, "fragment"};
    return emit_modulation(p) + stage;
}

void validate_draw(const BatchDraw& d, const BatchImage& target, size_t i) {
    validate_raster(d.raster, target.width, target.height, i);
    if (d.vertex.size() != primitive_words ||
        d.fragment.size() != (d.route == PrimitiveRoute::interpolated ? masked_words : modulation_words))
        throw Error{"invalid_batch_shader", i};
    if (d.vertices.size() != d.raster.vertex_count * PrimitiveProgram::record_bytes)
        throw Error{"invalid_batch_vertices", i};
    for (unsigned j : {0u, 1u})
        if (d.texture_dimensions[j] <= 0 || !std::isnormal(d.viewport[j]) || d.viewport[j] <= 0)
            throw Error{"invalid_primitive_divisor", i};
    // Conservative limits for the supported modulation profile.
    // Position W is one. Interpolation stays within the vertex extrema.
    // PARAM0 supplies UNORM color.xy, while PARAM1 may exceed either edge.
    constexpr double uv_limit = 16;
    double max_v = d.route == PrimitiveRoute::modulation_param1 ? 0.0 : 1.0;
    for (size_t pos = 0; pos < d.vertices.size(); pos += PrimitiveProgram::record_bytes) {
        float input[4];
        std::memcpy(input, d.vertices.data() + pos, sizeof(input));
        for (unsigned j : {0u, 1u}) {
            if (!std::isfinite(2 * (input[j] / d.viewport[j])) || !std::isfinite(input[j+2]))
                throw Error{"invalid_primitive_vertex", i};
            if (d.route == PrimitiveRoute::modulation_param1) {
                const auto magnitude = std::abs(double(input[j+2])) / d.texture_dimensions[j];
                if (magnitude > uv_limit) throw Error{"invalid_modulation_uv", i};
                if (j == 1) max_v = std::max(max_v, magnitude);
            }
        }
    }
    if (d.route != PrimitiveRoute::interpolated) {
        const auto [a, f, p] = d.modulation;
        if (!std::isfinite(f) || !std::isfinite(p))
            throw Error{"invalid_modulation_parameters", i};
        // Leave exponent headroom for both 2*A and (u + 2*A - 1)/(2*A).
        // Bound the full angle before range reduction, including V outside
        // [0,1]. Double arithmetic prevents overflow in the check itself.
        const double angle = std::abs(double(f)) * max_v + std::abs(double(p));
        if (!(a >= 0x1p-120f && a <= 0x1p120f) || !(angle <= 256 * 2 * std::numbers::pi))
            throw Error{"invalid_modulation_parameters", i};
    }
}

// A replicated dword is invariant under tiling and row padding. No
// inference about the layout of nonuniform guest memory is permitted.
void validate_clear(const BatchImage& image, const FillBatch* fills) {
    if (!fills || !image.bytes.empty() || image.width % 64 || image.row_bytes != image.width * 4)
        throw Error{"invalid_batch_fill", 0, image.fill};
    for (size_t i = 0; i < fills->destinations(); ++i) {
        const auto extent = fills->extent(i);
        if (extent.address != image.fill) continue;
        const auto value = fills->expected(i);
        if (extent.size < size_t(image.row_bytes) * image.height ||
            !std::ranges::all_of(value, [&](auto component) { return component == value[0]; }))
            throw Error{"invalid_batch_clear", i, image.fill};
        return;
    }
    throw Error{"missing_batch_clear", 0, image.fill};
}

struct Plan {
    std::map<Address, const BatchImage*> images;
    std::vector<Key> keys;
    std::set<Key> required;
    Plan(std::span<const BatchImage> input, std::span<const BatchDraw> draws,
         Address final_target, const FillBatch* fills) {
        if (input.empty() || input.size() > max_images || draws.empty() || draws.size() > max_draws)
            throw Error{"invalid_batch_size", 0};
        size_t remaining = budget;
        for (const auto& image : input) {
            if (!image.id || !image.width || !image.height || image.width > 16384 ||
                image.height > 16384 || image.row_bytes < 4*image.width ||
                image.row_bytes % 4 || image.row_bytes > 65536 ||
                !images.emplace(image.id, &image).second)
                throw Error{"invalid_batch_image", 0, image.id};
            const auto size = size_t(image.row_bytes) * image.height;
            if (size > remaining) throw Error{"batch_texture_limit", 0};
            remaining -= size;
            if (image.fill) validate_clear(image, fills);
            else if (image.bytes.size() != size) throw Error{"invalid_batch_rows", 0, image.id};
        }
        bool written = false;
        for (const auto& d : draws) {
            if (d.source == d.target || !images.contains(d.source) || !images.contains(d.target))
                throw Error{"invalid_batch_binding", keys.size()};
            validate_draw(d, *images.at(d.target), keys.size());
            written |= d.target == final_target;
            keys.push_back({d.route, {d.vertex.begin(), d.vertex.end()},
                            {d.fragment.begin(), d.fragment.end()}});
            required.insert(keys.back());
            if (required.size() > max_variants) throw Error{"batch_shader_limit", keys.size()-1};
        }
        if (!written) throw Error{"missing_batch_target", 0, final_target};
    }
};
}

struct BatchRenderer::Resources {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLSamplerState> sampler;
    FillRenderer fills;
    struct Variant {
        id<MTLLibrary> library;
        id<MTLRenderPipelineState> pipelines[blend_mode_count]{};
    };
    std::map<Key, Variant> shaders;
    std::map<Address, id<MTLTexture>> textures;
    unsigned translations{}, pipelines{}, allocations{};
    uint64_t completion_us{};

    int prepare(const Plan& plan, std::span<const BatchDraw> draws) {
        // Validate every missing program before creating or evicting objects.
        std::map<Key, std::string> sources;
        for (const auto& key : plan.required)
            if (!shaders.contains(key)) sources.emplace(key, translate(key));
        if (!device) device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        if (!queue) queue = [device newCommandQueue];
        if (!sampler) {
            auto sampling = [MTLSamplerDescriptor new];
            sampling.normalizedCoordinates = YES;
            sampling.minFilter = sampling.magFilter = MTLSamplerMinMagFilterNearest;
            sampling.sAddressMode = sampling.tAddressMode = MTLSamplerAddressModeClampToEdge;
            sampler = [device newSamplerStateWithDescriptor:sampling];
        }
        if (!queue || !sampler) return fail("batch_resources");

        if (shaders.size() + sources.size() > max_variants)
            std::erase_if(shaders, [&](const auto& item) { return !plan.required.contains(item.first); });
        for (const auto& [key, source] : sources) {
            auto options = [MTLCompileOptions new];
            if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
            else options.fastMathEnabled = NO;
#endif
            NSError* error = nil;
            auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                               options:options error:&error];
            if (!library) return fail("batch_compile ", error);
            shaders[key].library = library;
            ++translations;
        }
        for (size_t i = 0; i < draws.size(); ++i) {
            auto& variant = shaders.at(plan.keys[i]);
            const auto blend = draws[i].raster.blend;
            auto& pipeline = variant.pipelines[static_cast<unsigned>(blend)];
            if (pipeline) continue;
            auto desc = [MTLRenderPipelineDescriptor new];
            desc.vertexFunction = [variant.library newFunctionWithName:@"triangle"];
            desc.fragmentFunction = [variant.library newFunctionWithName:@"pixel_main"];
            desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            configure_blend(desc.colorAttachments[0], blend);
            NSError* error = nil;
            pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
            if (!pipeline) return fail("batch_pipeline ", error);
            ++pipelines;
        }
        std::erase_if(textures, [&](const auto& item) {
            auto it = plan.images.find(item.first);
            return it == plan.images.end() || item.second.width != it->second->width ||
                   item.second.height != it->second->height;
        });
        for (const auto& [id, image] : plan.images) {
            auto& texture = textures[id];
            if (!texture) {
                auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                           width:image->width height:image->height mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                texture = [device newTextureWithDescriptor:td];
                if (!texture) return fail("batch_texture");
                ++allocations;
            }
            if (!image->fill)
                [texture replaceRegion:MTLRegionMake2D(0,0,image->width,image->height) mipmapLevel:0
                             withBytes:image->bytes.data() bytesPerRow:image->row_bytes];
        }
        return 0;
    }

    int clear(id<MTLCommandBuffer> commands, const Plan& plan, const FillBatch& batch) {
        std::vector<FillEncoder::Destination> buffers;
        if (int rc = FillEncoder::encode(fills, commands, batch, buffers)) return rc;
        auto blit = [commands blitCommandEncoder];
        if (!blit) return fail("batch_blit");
        for (const auto& [id, image] : plan.images) {
            if (!image->fill) continue;
            const auto src = std::ranges::find(buffers, image->fill, &FillEncoder::Destination::address);
            [blit copyFromBuffer:src->buffer sourceOffset:0 sourceBytesPerRow:image->row_bytes
             sourceBytesPerImage:image->row_bytes*image->height
                      sourceSize:MTLSizeMake(image->width,image->height,1)
                       toTexture:textures.at(id) destinationSlice:0 destinationLevel:0
               destinationOrigin:MTLOriginMake(0,0,0)];
        }
        [blit endEncoding];
        return 0;
    }

    int draw(id<MTLCommandBuffer> commands, const Key& key, const BatchDraw& d) {
        // A new pass per draw with tracked textures allows each stored
        // target to be sampled or loaded by subsequent passes on the GPU.
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto color = pass.colorAttachments[0];
        color.texture = textures.at(d.target);
        color.loadAction = MTLLoadActionLoad;
        color.storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return fail("batch_encoder");
        const auto& r = d.raster;
        [encoder setRenderPipelineState:shaders.at(key).pipelines[static_cast<unsigned>(r.blend)]];
        [encoder setViewport:MTLViewport{r.x,r.y,r.width,r.height,0,1}];
        [encoder setScissorRect:MTLScissorRect{r.left,r.top,r.scissor_width,r.scissor_height}];
        [encoder setVertexBytes:d.vertices.data() length:d.vertices.size() atIndex:0];
        struct Uniforms {
            std::array<float,2> viewport;
            std::array<int32_t,2> dimensions;
        } uniforms{d.viewport, d.texture_dimensions};
        static_assert(sizeof(Uniforms) == 16);
        [encoder setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
        [encoder setFragmentTexture:textures.at(d.source) atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        if (d.route != PrimitiveRoute::interpolated) {
            [encoder setFragmentBytes:d.modulation.data() length:2*sizeof(float) atIndex:0];
            [encoder setFragmentBytes:&d.modulation[2] length:sizeof(float) atIndex:1];
        }
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:r.vertex_count];
        [encoder endEncoding];
        return 0;
    }
};

BatchRenderer::BatchRenderer() : resources(std::make_unique<Resources>()) {}
BatchRenderer::~BatchRenderer() = default;
unsigned BatchRenderer::translations() const { return resources->translations; }
unsigned BatchRenderer::pipelines() const { return resources->pipelines; }
unsigned BatchRenderer::allocations() const { return resources->allocations; }
uint64_t BatchRenderer::completion_us() const { return resources->completion_us; }

int BatchRenderer::run(std::span<const BatchImage> images, std::span<const BatchDraw> draws,
                       Address final_target, std::vector<uint8_t>& out, const FillBatch* fills) {
    using namespace std::chrono;
    @autoreleasepool {
        const auto start = steady_clock::now();
        const Plan plan(images, draws, final_target, fills);
        auto& r = *resources;
        if (int rc = r.prepare(plan, draws)) return rc;
        auto commands = [r.queue commandBuffer];
        if (!commands) return fail("batch_commands");
        if (fills)
            if (int rc = r.clear(commands, plan, *fills)) return rc;
        for (size_t i = 0; i < draws.size(); ++i)
            if (int rc = r.draw(commands, plan.keys[i], draws[i])) return rc;
        [commands commit];
        [commands waitUntilCompleted];
        const auto done = steady_clock::now();
        if (commands.status != MTLCommandBufferStatusCompleted) return fail("batch_execution ", commands.error);
        auto target = r.textures.at(final_target);
        std::vector<uint8_t> result(target.width * target.height * 4);
        [target getBytes:result.data() bytesPerRow:target.width*4
              fromRegion:MTLRegionMake2D(0,0,target.width,target.height) mipmapLevel:0];
        out.swap(result);
        r.completion_us = duration_cast<microseconds>(done-start).count();
        return 0;
    }
}
