#include "batch_renderer.hpp"
#include "metal_blend.hpp"
#include "parallel.hpp"
#include "gpu/shader/alpha_composite_msl.hpp"
#include "gpu/shader/color_program_msl.hpp"
#include "gpu/shader/filter_msl.hpp"
#include "gpu/shader/masked_msl.hpp"
#include "gpu/shader/procedural_msl.hpp"
#include "gpu/shader/modulation_msl.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <map>
#include <numbers>
#include <set>
#include <stdexcept>
#include <variant>

using namespace ps5::gpu;

namespace {
constexpr size_t max_images = 64, max_draws = 128, max_variants = 16;
constexpr size_t budget = 128 * 1024 * 1024;

// Validated attachment state is part of the pipeline, not the shader.
constexpr unsigned attachment_count = 2 * blend_mode_count;
unsigned attachment_index(const BatchDraw& draw) {
    return 2 * static_cast<unsigned>(draw.raster.blend) + (draw.write_mask == 14);
}

int fail(const char* message, NSError* error = nil) {
    std::cerr << message << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}

struct Key {
    PrimitiveRoute route;
    BatchFragment profile;
    std::vector<Word> vertex, fragment;
    auto operator<=>(const Key&) const = default;
};

bool is_filter(BatchFragment profile) {
    return profile == BatchFragment::horizontal_filter || profile == BatchFragment::vertical_filter;
}

bool uses_graph(BatchFragment profile) {
    return profile == BatchFragment::procedural || profile == BatchFragment::color;
}

using Graph = std::variant<ProceduralProgram, ColorProgram>;

std::string translate(const Key& key, std::shared_ptr<const Graph>& graph) {
    const auto vertex = decode_primitive(key.vertex);
    const auto stage = emit_primitive(vertex, key.route);
    if (key.profile == BatchFragment::procedural) {
        graph = std::make_shared<const Graph>(decode_procedural(key.fragment));
        return emit_procedural(std::get<ProceduralProgram>(*graph)) + stage;
    }
    if (key.profile == BatchFragment::color) {
        graph = std::make_shared<const Graph>(decode_color_program(key.fragment));
        return emit_color_program(std::get<ColorProgram>(*graph)) + stage;
    }
    if (is_filter(key.profile)) {
        const auto axis = key.profile == BatchFragment::horizontal_filter
            ? FilterAxis::horizontal : FilterAxis::vertical;
        const auto program = decode_filter(key.fragment);
        if (program.axis() != axis)
            throw Error{"invalid_filter_axis", 0, 0, 0, "fragment"};
        return emit_filter(program) + stage;
    }
    if (key.profile == BatchFragment::alpha_composite)
        return emit_alpha_composite(decode_alpha_composite(key.fragment)) + stage;
    if (key.profile == BatchFragment::interpolated) {
        const auto p = decode_interpolation(key.fragment);
        if (p.m0_sgpr() != 12 || p.resource_sgpr() != 0 || p.sampler_sgpr() != 8)
            throw Error{"unsupported_interpolation_bindings", p.sample_offset(), 0, 0, "fragment"};
        return emit_interpolation(p) + stage;
    }
    if (key.profile == BatchFragment::masked) {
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

// A route alone does not identify a program. Only the original two
// profiles can be inferred for callers predating explicit selection.
bool valid_fragment_size(BatchFragment profile, PrimitiveRoute route, size_t count, size_t i) {
    switch (profile) {
    case BatchFragment::masked:
        if (route == PrimitiveRoute::interpolated) return count == masked_words;
        break;
    case BatchFragment::interpolated:
        if (route == PrimitiveRoute::interpolated) return count == 29;
        break;
    case BatchFragment::modulated:
        if (route == PrimitiveRoute::modulation_param0 || route == PrimitiveRoute::modulation_param1)
            return count == modulation_words;
        break;
    case BatchFragment::horizontal_filter:
        if (route == PrimitiveRoute::modulation_param1) return count == horizontal_filter_words;
        break;
    case BatchFragment::vertical_filter:
        if (route == PrimitiveRoute::modulation_param1) return count == vertical_filter_words;
        break;
    case BatchFragment::procedural:
        // Variable arithmetic graph. The decoder requires END at the
        // exact span boundary before the program can enter the cache.
        if (route == PrimitiveRoute::modulation_param1) return count && count <= max_procedural_words;
        break;
    case BatchFragment::color:
        if (route == PrimitiveRoute::modulation_param1) return count && count <= max_color_words;
        break;
    case BatchFragment::alpha_composite:
        if (route == PrimitiveRoute::modulation_param1) return count == alpha_composite_words;
        break;
    }
    throw Error{"invalid_batch_route", i};
}

std::array<float,2> validate_draw(const BatchDraw& d, BatchFragment profile,
                                  const BatchImage& target, size_t i) try {
    validate_raster(d.raster, target.width, target.height, i);
    validate_write_mask(d.write_mask, i);
    if (d.vertex.size() != primitive_words || !valid_fragment_size(profile, d.route, d.fragment.size(), i))
        throw Error{"invalid_batch_shader", i};
    if (d.vertices.size() != d.raster.vertex_count * PrimitiveProgram::record_bytes)
        throw Error{"invalid_batch_vertices", i};
    for (unsigned j : {0u, 1u})
        if (d.texture_dimensions[j] <= 0 || !std::isnormal(d.viewport[j]) || d.viewport[j] <= 0)
            throw Error{"invalid_primitive_divisor", i};
    // Conservative limits for texture coordinates passed through PARAM1.
    // Position W is one. Interpolation stays within the vertex extrema.
    // PARAM0 supplies UNORM color.xy, while PARAM1 may exceed either edge.
    if (is_filter(profile)) validate_filter_spacing(d.filter_step, i);
    std::array<float,2> max_abs_uv{};
    constexpr double uv_limit = 16;
    double max_v = d.route == PrimitiveRoute::modulation_param1 ? 0.0 : 1.0;
    for (size_t pos = 0; pos < d.vertices.size(); pos += PrimitiveProgram::record_bytes) {
        float input[4];
        std::memcpy(input, d.vertices.data() + pos, sizeof(input));
        for (unsigned j : {0u, 1u}) {
            if (!std::isfinite(2 * (input[j] / d.viewport[j])) || !std::isfinite(input[j+2]))
                throw Error{"invalid_primitive_vertex", i};
            if (d.route == PrimitiveRoute::modulation_param1 || profile == BatchFragment::interpolated) {
                const auto magnitude = std::abs(double(input[j+2])) / d.texture_dimensions[j];
                if (magnitude > uv_limit)
                    throw Error{profile == BatchFragment::modulated ? "invalid_modulation_uv" : "invalid_batch_uv", i};
                if (uses_graph(profile)) {
                    // Mirror the vertex stage's reciprocal then multiply.
                    const float uv = input[j+2] * (1.0f / float(d.texture_dimensions[j]));
                    max_abs_uv[j] = std::max(max_abs_uv[j], std::abs(uv));
                }
                if (j == 1) max_v = std::max(max_v, magnitude);
            }
        }
    }
    if (profile == BatchFragment::modulated) {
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
    return max_abs_uv;
} catch (Error& error) {
    error.draw_index = i;
    throw;
}

// A replicated dword is invariant under tiling and row padding. No
// inference about the layout of nonuniform guest memory is permitted.
void validate_clear(const BatchImage& image, const FillBatch::StepInfo& step) {
    if (step.extent.size < size_t(image.row_bytes) * image.height ||
        !std::ranges::all_of(step.expected, [&](auto value) { return value == step.expected[0]; }))
        throw Error{"invalid_batch_clear", step.offset, image.fill};
}

// One group ends before a draw, or after all draws. An image can be
// overwritten several times inside one group but only its last value
// reaches the next render pass. Unrelated compute work needs no blit.
struct ClearGroup {
    size_t prior_draws, first, count;
    struct Copy {
        const BatchImage* image;
        size_t step;
    };
    std::map<size_t, Copy> copies;
};

struct Plan {
    std::map<Address, const BatchImage*> images;
    std::vector<ClearGroup> groups;
    std::vector<Key> keys;
    std::vector<std::array<float,2>> max_abs_uv;
    std::set<Key> required;
    Plan(std::span<const BatchImage> input, std::span<const BatchDraw> draws,
         Address final_target, const FillBatch* fills) {
        if (input.empty() || input.size() > max_images || draws.empty() || draws.size() > max_draws)
            throw Error{"invalid_batch_size", 0};
        std::map<Address, const BatchImage*> backed;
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
            if (image.fill) {
                if (!fills || !image.bytes.empty() || image.width % 64 || image.row_bytes != image.width * 4)
                    throw Error{"invalid_batch_fill", 0, image.fill};
                if (!backed.emplace(image.fill, &image).second)
                    throw Error{"duplicate_batch_fill", 0, image.fill};
            } else if (image.bytes.size() != size) throw Error{"invalid_batch_rows", 0, image.id};
        }

        // Resolve every use before touching the device or any warm cache.
        std::map<Address, size_t> initialized;
        if (fills) {
            for (size_t i = 0; i < fills->dispatches(); ++i) {
                const auto step = fills->step(i);
                if (step.prior_draws > draws.size())
                    throw Error{"invalid_batch_fill_order", step.offset};
                if (groups.empty() || groups.back().prior_draws != step.prior_draws)
                    groups.push_back({step.prior_draws, i, 0, {}});
                auto& group = groups.back();
                ++group.count;
                const auto it = backed.find(step.extent.address);
                if (it == backed.end()) continue;
                group.copies[step.slot] = {it->second, i};
                initialized.try_emplace(it->first, step.prior_draws);
            }
            for (const auto& group : groups)
                for (const auto& [slot, copy] : group.copies)
                    validate_clear(*copy.image, fills->step(copy.step));
        }
        for (const auto& [address, image] : backed)
            if (!initialized.contains(address)) throw Error{"missing_batch_clear", 0, address};

        bool written = false;
        for (const auto& d : draws) {
            if (d.source == d.target || !images.contains(d.source) || !images.contains(d.target))
                throw Error{"invalid_batch_binding", keys.size()};
            const auto profile = d.profile.value_or(d.route == PrimitiveRoute::interpolated
                ? BatchFragment::masked : BatchFragment::modulated);
            for (Address id : d.extra_sources) {
                if (profile == BatchFragment::alpha_composite) {
                    if (id == d.target || !images.contains(id))
                        throw Error{"invalid_batch_binding", keys.size()};
                } else if (id) throw Error{"unexpected_batch_source", keys.size()};
            }
            // Both the attachment load and all sampled slots must see
            // initialized data at this boundary, even on a warm renderer.
            for (const auto id : {d.source, d.target, d.extra_sources[0], d.extra_sources[1]}) {
                if (!id) continue; // Only unused extra slots may be zero.
                const auto address = images.at(id)->fill;
                if (address && initialized.at(address) > keys.size())
                    throw Error{"uninitialized_batch_image", keys.size(), address};
            }
            max_abs_uv.push_back(validate_draw(d, profile, *images.at(d.target), keys.size()));
            written |= d.target == final_target;
            keys.push_back({d.route, profile, {d.vertex.begin(), d.vertex.end()},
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
        std::shared_ptr<const Graph> graph;
        id<MTLRenderPipelineState> pipelines[attachment_count]{};
    };
    std::map<Key, Variant> shaders;
    std::map<Address, id<MTLTexture>> textures;
    unsigned translations{}, pipelines{}, allocations{};
    uint64_t texture_hits{}, shader_hits{}, render_hits{};
    uint64_t completion_us{};
    uint64_t last_token{}, leased{};
    std::atomic<uint64_t> completed{};

    int encode(std::span<const BatchImage> images, std::span<const BatchDraw> draws,
               Address final_target, const FillBatch* batch, id<MTLCommandBuffer> __strong& commands) {
        if (leased) return fail("batch_busy");
        const Plan plan(images, draws, final_target, batch);
        if (int rc = prepare(plan, draws)) return rc;
        commands = [queue commandBuffer];
        if (!commands) return fail("batch_commands");
        FillEncoder encoder;
        if (batch)
            if (int rc = encoder.prepare(fills, commands, *batch)) return rc;
        auto group = plan.groups.begin();
        for (size_t i = 0; i <= draws.size(); ++i) {
            if (group != plan.groups.end() && group->prior_draws == i) {
                if (int rc = clear(commands, encoder, *group)) return rc;
                ++group;
            }
            if (i == draws.size()) break; // Include clears after the last pass.
            if (int rc = draw(commands, plan.keys[i], draws[i])) return rc;
        }
        return 0;
    }

    int prepare(const Plan& plan, std::span<const BatchDraw> draws) {
        // Preserve first-use order separately from the sorted cache keys.
        // Copy only missing variants. No worker touches a published entry.
        struct Pending {
            Variant variant{};
            bool requested[attachment_count]{};
            NSError* library_error = nil;
        };
        struct Program {
            size_t draw;
            Pending* pending;
            std::string source;
        };
        struct Pipeline {
            size_t draw;
            Pending* pending;
            NSError* error = nil;
        };
        std::map<Key, Pending> staged;
        std::vector<Program> programs;
        std::vector<Pipeline> states;
        for (size_t i = 0; i < draws.size(); ++i) {
            const auto& key = plan.keys[i];
            const auto index = attachment_index(draws[i]);
            const auto cached = shaders.find(key);
            if (cached != shaders.end() && cached->second.pipelines[index]) continue;
            auto [it, first] = staged.try_emplace(key);
            auto& pending = it->second;
            if (first) {
                if (cached == shaders.end()) programs.push_back({i, &pending, {}});
                else pending.variant = cached->second;
            }
            if (!std::exchange(pending.requested[index], true))
                states.push_back({i, &pending});
        }

        // Finish validation before creating Metal objects. A failed decode
        // keeps its shader-relative word offset and the first requesting draw.
        metal::parallel_jobs(programs.size(), [&](size_t i) {
            auto& job = programs[i];
            try {
                job.source = translate(plan.keys[job.draw], job.pending->variant.graph);
            } catch (Error& error) {
                error.draw_index = job.draw;
                throw;
            }
        });
        // Constants and UVs vary independently of the shader key. Check
        // every use against the immutable graph, including warm pipelines.
        for (size_t i = 0; i < draws.size(); ++i) {
            const auto& key = plan.keys[i];
            if (!uses_graph(key.profile)) continue;
            const auto it = staged.find(key);
            const auto& variant = it == staged.end() ? shaders.at(key) : it->second.variant;
            try {
                const auto& draw = draws[i];
                if (key.profile == BatchFragment::color)
                    std::get<ColorProgram>(*variant.graph).validate_inputs(
                        draw.modulation, draw.color, plan.max_abs_uv[i]);
                else
                    std::get<ProceduralProgram>(*variant.graph).validate_inputs(
                        draw.modulation, plan.max_abs_uv[i]);
            } catch (Error& error) {
                error.draw_index = i;
                throw;
            }
        }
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

        metal::parallel_jobs(programs.size(), [&](size_t i) {
            @autoreleasepool {
                auto& job = programs[i];
                auto options = [MTLCompileOptions new];
                if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
                else options.fastMathEnabled = NO;
#endif
                NSError* error = nil;
                auto source = [NSString stringWithUTF8String:job.source.c_str()];
                job.pending->variant.library = [device newLibraryWithSource:source options:options error:&error];
                job.pending->library_error = error;
            }
        });
        metal::parallel_jobs(states.size(), [&](size_t i) {
            @autoreleasepool {
                auto& job = states[i];
                auto& variant = job.pending->variant;
                if (!variant.library) return;
                const auto& draw = draws[job.draw];
                auto desc = [MTLRenderPipelineDescriptor new];
                desc.vertexFunction = [variant.library newFunctionWithName:@"triangle"];
                desc.fragmentFunction = [variant.library newFunctionWithName:@"pixel_main"];
                auto color = desc.colorAttachments[0];
                color.pixelFormat = MTLPixelFormatRGBA8Unorm;
                configure_blend(color, draw.raster.blend);
                // Metal and CB_TARGET_MASK assign opposite bits to red.
                if (draw.write_mask == 14)
                    color.writeMask = MTLColorWriteMaskGreen | MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha;
                NSError* error = nil;
                variant.pipelines[attachment_index(draw)] =
                    [device newRenderPipelineStateWithDescriptor:desc error:&error];
                job.error = error;
            }
        });
        // Inspect results in draw order even across library and pipeline
        // failures. Do not evict usable programs for an unsuccessful batch.
        for (const auto& job : states) {
            const auto& variant = job.pending->variant;
            const auto index = attachment_index(draws[job.draw]);
            if (variant.pipelines[index]) continue;
            std::cerr << "draw=" << job.draw << ' ';
            if (!variant.library) return fail("batch_compile ", job.pending->library_error);
            return fail("batch_pipeline ", job.error);
        }
        if (shaders.size() + programs.size() > max_variants)
            std::erase_if(shaders, [&](const auto& item) { return !plan.required.contains(item.first); });
        for (auto& [key, pending] : staged)
            shaders.insert_or_assign(key, std::move(pending.variant));
        translations += programs.size();
        pipelines += states.size();
        shader_hits += plan.required.size() - programs.size();
        render_hits += draws.size() - states.size();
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
            else ++texture_hits;
            if (!image->fill)
                [texture replaceRegion:MTLRegionMake2D(0,0,image->width,image->height) mipmapLevel:0
                             withBytes:image->bytes.data() bytesPerRow:image->row_bytes];
        }
        return 0;
    }

    int clear(id<MTLCommandBuffer> commands, FillEncoder& encoder, const ClearGroup& group) {
        if (int rc = encoder.group(group.first, group.count)) return rc;
        if (group.copies.empty()) return 0;
        auto blit = [commands blitCommandEncoder];
        if (!blit) return fail("batch_blit");
        for (const auto& [slot, copy] : group.copies) {
            const auto* image = copy.image;
            const auto& src = encoder.destinations().at(slot);
            [blit copyFromBuffer:src.buffer sourceOffset:0 sourceBytesPerRow:image->row_bytes
             sourceBytesPerImage:image->row_bytes*image->height
                      sourceSize:MTLSizeMake(image->width,image->height,1)
                       toTexture:textures.at(image->id) destinationSlice:0 destinationLevel:0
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
        [encoder setRenderPipelineState:shaders.at(key).pipelines[attachment_index(d)]];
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
        if (key.profile == BatchFragment::alpha_composite) {
            [encoder setFragmentTexture:textures.at(d.extra_sources[0]) atIndex:1];
            [encoder setFragmentTexture:textures.at(d.extra_sources[1]) atIndex:2];
        } else if (is_filter(key.profile)) {
            [encoder setFragmentBytes:&d.filter_step length:sizeof(float) atIndex:0];
        } else if (key.profile == BatchFragment::modulated || uses_graph(key.profile)) {
            [encoder setFragmentBytes:d.modulation.data() length:2*sizeof(float) atIndex:0];
            [encoder setFragmentBytes:&d.modulation[2] length:sizeof(float) atIndex:1];
            if (key.profile == BatchFragment::color)
                [encoder setFragmentBytes:d.color.data() length:4*sizeof(float) atIndex:2];
        }
        const auto primitive = r.topology == PrimitiveTopology::line_list
            ? MTLPrimitiveTypeLine : MTLPrimitiveTypeTriangle;
        [encoder drawPrimitives:primitive vertexStart:0 vertexCount:r.vertex_count];
        [encoder endEncoding];
        return 0;
    }
};

BatchRenderer::BatchRenderer() : resources(std::make_shared<Resources>()) {}
BatchRenderer::BatchRenderer(id<MTLDevice> device) : BatchRenderer() {
    if (!device) throw std::invalid_argument("missing_batch_device");
    resources->device = device;
}
BatchRenderer::~BatchRenderer() = default;
unsigned BatchRenderer::translations() const { return resources->translations; }
unsigned BatchRenderer::pipelines() const { return resources->pipelines; }
unsigned BatchRenderer::allocations() const { return resources->allocations; }
uint64_t BatchRenderer::completion_us() const { return resources->completion_us; }

ps5::gpu::metal::CacheStats BatchRenderer::stats() const {
    auto result = resources->fills.stats();
    result.textures = resources->allocations;
    result.translations = resources->translations;
    result.render_pipelines = resources->pipelines;
    result.texture_hits = resources->texture_hits;
    result.shader_hits = resources->shader_hits;
    result.render_hits = resources->render_hits;
    for (const auto& [address, texture] : resources->textures)
        result.retained_bytes += texture.allocatedSize;
    return result;
}

int BatchRenderer::run(std::span<const BatchImage> images, std::span<const BatchDraw> draws,
                       Address final_target, std::vector<uint8_t>& out, const FillBatch* fills) {
    using namespace std::chrono;
    @autoreleasepool {
        const auto start = steady_clock::now();
        auto& r = *resources;
        id<MTLCommandBuffer> commands = nil;
        if (int rc = r.encode(images, draws, final_target, fills, commands)) return rc;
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

int BatchRenderer::submit(std::span<const BatchImage> images, std::span<const BatchDraw> draws,
                          Address final_target, const FillBatch* fills, uint64_t token,
                          Completion completion) {
    @autoreleasepool {
        // The block retains the complete resource set through completion.
        // It never dereferences the renderer or borrowed batch afterwards.
        auto owner = resources;
        if (!completion || token <= owner->last_token) return fail("invalid_batch_request");
        id<MTLCommandBuffer> commands = nil;
        if (int rc = owner->encode(images, draws, final_target, fills, commands)) return rc;
        auto texture = owner->textures.at(final_target);
        owner->leased = owner->last_token = token;
        [commands addCompletedHandler:^(id<MTLCommandBuffer> result) {
            const auto start = result.GPUStartTime;
            const auto seconds = start > 0 ? result.GPUEndTime - start : 0;
            NSError *error = nil;
            if (result.status != MTLCommandBufferStatusCompleted)
                error = result.error ?: [NSError errorWithDomain:@"BatchRenderer" code:1 userInfo:nil];
            owner->completed.store(token);
            completion(token, error ? nil : texture,
                       std::isfinite(seconds) && seconds > 0 ? seconds : 0, error);
        }];
        [commands commit];
        return 0;
    }
}

bool BatchRenderer::retire(uint64_t token) {
    if (!token || token != resources->leased || token != resources->completed.load()) return false;
    resources->leased = 0;
    return true;
}
