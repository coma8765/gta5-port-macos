#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <CommonCrypto/CommonDigest.h>

#include "compiled_artifact.hpp"
#include "gpu/tiled.hpp"
#include "gpu/metal/metal_blend.hpp"
#include "gpu/primitive_views.hpp"
#include "gpu/first_draw_inputs.hpp"
#include "gpu/metal/fill_renderer.hpp"

#include <iostream>

#include <bit>
#include <charconv>
#include <fstream>
#include <set>
#include <string>

namespace ps5::gpu {
namespace {

[[noreturn]] void fail(const char* reason) {
    throw Error{reason, 0, 0, 0, "artifact"};
}

std::vector<uint8_t> read(const char* path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) fail("compiled_artifact_unavailable");
    const auto size = file.tellg();
    if (size <= 0 || size > max_compiled_draw_bytes) fail("invalid_compiled_artifact_size");
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if (!file.seekg(0).read(reinterpret_cast<char*>(bytes.data()), bytes.size()) ||
        file.peek() != std::char_traits<char>::eof())
        fail("compiled_artifact_read_failed");
    return bytes;
}

NSString* digest(std::span<const uint8_t> bytes) {
    unsigned char hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), hash);
    NSMutableString* text = [NSMutableString stringWithCapacity:2 * sizeof(hash)];
    for (const auto b : hash) [text appendFormat:@"%02x", unsigned(b)];
    return text;
}

NSString* digest(std::span<const Word> words) {
    static_assert(std::endian::native == std::endian::little);
    return digest({reinterpret_cast<const uint8_t*>(words.data()), words.size_bytes()});
}

NSDictionary* object(id value) {
    if (![value isKindOfClass:NSDictionary.class]) fail("invalid_compiled_metadata");
    return value;
}

NSArray* array(id value, NSUInteger limit = 65536) {
    if (![value isKindOfClass:NSArray.class] || [value count] > limit)
        fail("invalid_compiled_metadata");
    return value;
}

uint64_t integer(id value, uint64_t max) {
    if (![value isKindOfClass:NSNumber.class] || CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID())
        fail("invalid_compiled_metadata");
    NSString* str = [value stringValue];
    const auto raw = str.UTF8String;
    uint64_t number = 0;
    const auto end = raw + str.length;
    const auto result = std::from_chars(raw, end, number);
    if (result.ec != std::errc{} || result.ptr != end || number > max)
        fail("invalid_compiled_metadata");
    return number;
}

Word word(id value) {
    return static_cast<Word>(integer(value, UINT32_MAX));
}

std::vector<Word> words(id value) {
    std::vector<Word> result;
    for (id item in array(value)) result.push_back(word(item));
    return result;
}

bool boolean(id value) {
    if (!value || CFGetTypeID((__bridge CFTypeRef)value) != CFBooleanGetTypeID())
        fail("invalid_compiled_metadata");
    return [value boolValue];
}

std::vector<bool> flags(id value) {
    std::vector<bool> result;
    if (value) for (id flag in array(value)) result.push_back(boolean(flag));
    return result;
}

bool inspect_spirv(std::span<const Word> spirv, CompiledStage stage) {
    if (spirv.size() < 5 || spirv[0] != 0x07230203 || spirv[1] < 0x00010000 ||
        spirv[1] > 0x00010600 || (spirv[1] & 0xff) || !spirv[3] || spirv[4])
        fail("invalid_compiled_spirv");
    bool entry = false, memory_model = false, physical = false;
    for (size_t i = 5; i < spirv.size();) {
        const auto count = spirv[i] >> 16;
        const auto opcode = spirv[i] & 0xffff;
        if (!count || count > spirv.size() - i) fail("invalid_compiled_spirv");
        if (opcode == 14) { // OpMemoryModel
            if (count != 3 || memory_model) fail("invalid_compiled_spirv");
            memory_model = true;
            physical |= spirv[i + 1] != 0; // Only Logical addressing is supported.
        } else if (opcode == 17) { // OpCapability
            if (count != 2) fail("invalid_compiled_spirv");
            physical |= spirv[i + 1] == 5347; // PhysicalStorageBufferAddresses
        } else if (opcode == 15) { // OpEntryPoint "main"
            if (count < 5 || entry || spirv[i + 1] != static_cast<Word>(stage) ||
                !spirv[i + 2] || spirv[i + 2] >= spirv[3] || spirv[i + 3] != 0x6e69616d ||
                spirv[i + 4] != 0)
                fail("invalid_compiled_stage_entry");
            entry = true;
        }
        i += count;
    }
    if (!entry || !memory_model) fail("invalid_compiled_spirv");
    return physical;
}

struct StageInput {
    Word queue, sequence, offset, first_vertex, vertex_count;
    CompiledModule module;
};

StageInput stage(NSString* capture_hash, CompiledStage expected, const char* spv, const char* json) {
    const auto metadata = read(json);
    const auto code = read(spv);
    NSData* data = [NSData dataWithBytes:metadata.data() length:metadata.size()];
    const auto fields = object([NSJSONSerialization JSONObjectWithData:data options:0 error:nil]);
    if (word(fields[@"version"]) != 2) fail("unsupported_compiled_metadata_version");
    const auto name = expected == CompiledStage::vertex ? @"vertex" : @"fragment";
    if (![name isEqual:fields[@"stage"]] || ![@"main" isEqual:fields[@"entry_point"]])
        fail("invalid_compiled_stage_entry");
    if (![capture_hash isEqual:fields[@"capture_sha256"]]) fail("compiled_draw_capture_mismatch");
    if (![digest(code) isEqual:fields[@"spirv_sha256"]]) fail("compiled_module_hash_mismatch");
    const auto draw = object(fields[@"draw"]);
    StageInput input{};
    input.queue = word(draw[@"queue"]);
    input.sequence = word(draw[@"sequence"]);
    input.offset = word(draw[@"packet_word_offset"]);
    input.first_vertex = word(draw[@"first_vertex"]);
    input.vertex_count = word(draw[@"vertex_count"]);
    auto& module = input.module;
    module.stage = expected;
    module.guest_entry = integer(fields[@"guest_entry"], (Address{1} << 48) - 1);
    module.runtime_abi = word(fields[@"runtime_abi_version"]);
    module.physical_address_abi = word(fields[@"bda_abi_version"]);
    module.push_offset = word(fields[@"push_constant_offset_bytes"]);
    if (!module.guest_entry || module.guest_entry % 4 || !module.runtime_abi ||
        code.size() % 4 || code.size() / 4 != word(fields[@"spirv_words"]))
        fail("invalid_compiled_stage_metadata");
    for (size_t i = 0; i < code.size(); i += 4)
        module.spirv.push_back(Word(code[i]) | Word(code[i+1]) << 8 | Word(code[i+2]) << 16 | Word(code[i+3]) << 24);
    module.physical_addresses = inspect_spirv(module.spirv, expected);

    std::set<std::pair<Word, Word>> slots;
    for (id item in array(fields[@"bindings"], 4096)) {
        const auto b = object(item);
        const auto kind = static_cast<CompiledBindingKind>(word(b[@"kind"]));
        const auto role = static_cast<CompiledBindingRole>(word(b[@"role"]));
        if (kind > CompiledBindingKind::sampler || role > CompiledBindingRole::image_storage_table)
            fail("invalid_compiled_binding");
        CompiledBinding entry{word(b[@"set"]), word(b[@"binding"]), kind, role,
                              word(b[@"count"]), boolean(b[@"read_only"]), words(b[@"guest_descriptor"]),
                              words(b[@"buffer_extent"]), words(b[@"buffer_read_bound"]),
                              flags(b[@"buffer_written"]), flags(b[@"buffer_atomic"])};
        if (!entry.count || !slots.emplace(entry.descriptor_set, entry.binding).second)
            fail("invalid_compiled_binding");
        module.bindings.push_back(std::move(entry));
    }
    if (id attributes = fields[@"vertex_attributes"]) {
        std::set<Word> locations;
        for (id item in array(attributes, 32)) {
            const auto attr = object(item);
            CompiledVertexAttribute value{word(attr[@"location"]), word(attr[@"components"]),
                word(attr[@"fetch_index"]), word(attr[@"format_components"]), words(attr[@"guest_descriptor"])};
            if (expected != CompiledStage::vertex || value.location >= 31 || value.guest_descriptor.size() != 4 ||
                !locations.insert(value.location).second)
                fail("invalid_compiled_vertex_attribute");
            module.vertex_attributes.push_back(std::move(value));
        }
    }
    std::set<Word> ids;
    for (id item in array(fields[@"specialization"], 4096)) {
        const auto spec = object(item);
        const auto id = word(spec[@"id"]);
        if (!ids.insert(id).second) fail("invalid_compiled_specialization");
        module.specialization.push_back({id, word(spec[@"value"])});
    }
    for (id byte in array(fields[@"push_constants"], 65536))
        module.push_constants.push_back(static_cast<uint8_t>(integer(byte, UINT8_MAX)));
    if (module.push_offset > 65536 - module.push_constants.size() ||
        (module.push_offset | module.push_constants.size()) % 4)
        fail("invalid_compiled_stage_metadata");
    return input;
}
struct StageResources {
    std::array<uint8_t,128> push{};
    std::array<Word,3> sizes{};
    std::array<std::span<const uint8_t>,2> buffers;
};

StageResources stage_resources(const CompiledModule& module, const CompiledBinding& storage,
                               std::span<const Snapshot> snapshots, const FillBatch& fills,
                               const std::array<Float4Buffer,2>& guest_buffers, std::size_t offset) {
    if (storage.descriptor_set || storage.kind != CompiledBindingKind::storage_buffer ||
        storage.role != CompiledBindingRole::guest_buffers ||
        storage.count != 2 || storage.guest_descriptor.size() != 8 ||
        storage.buffer_extent.size() != 2 || storage.buffer_read_bound.size() != 2 ||
        storage.buffer_written != std::vector<bool>{false, false} ||
        storage.buffer_atomic != std::vector<bool>{false, false} ||
        module.push_offset || module.push_constants.empty() || module.push_constants.size() > 128)
        throw Error{"unsupported_metal_compiled_storage", offset, 0, 0, "renderer"};

    StageResources result{};
    std::ranges::copy(module.push_constants, result.push.begin());
    for (size_t i = 0; i < result.buffers.size(); ++i) {
        const auto* d = storage.guest_descriptor.data() + 4 * i;
        const Address address = d[0] | (Address(d[1] & 0xffff) << 32);
        if (d[1] >> 16 != 16 || d[3] != 0 || d[2] != guest_buffers[i].records() ||
            address != guest_buffers[i].address())
            throw Error{"compiled_storage_descriptor_mismatch", offset, 0, 0, "renderer"};
        const auto extent = storage.buffer_extent[i];
        if (!extent || extent % 4 || extent > Address(d[2]) * 16 || storage.buffer_read_bound[i] != extent)
            throw Error{"unsupported_compiled_storage_extent", offset, address, extent, "resource"};
        for (size_t step = 0; step < fills.dispatches(); ++step)
            if (fill_overlaps(fills.step(step).extent, address, extent))
                throw Error{"compiled_storage_fill_alias", offset, address, extent, "resource"};
        try {
            result.buffers[i] = resource_range(address, extent, snapshots);
        } catch (Error& e) {
            e.offset = offset;
            if (std::string_view(e.reason) == "missing_range") e.reason = "missing_compiled_storage_range";
            throw;
        }
        result.sizes[1 + i] = extent;
    }
    return result;
}

const CompiledBinding& binding(const CompiledModule& module, CompiledBindingKind kind,
                               CompiledBindingRole role, Word at,
                               std::size_t offset) {
    const auto it = std::ranges::find_if(module.bindings, [&](const auto& b) {
        return !b.descriptor_set && b.kind == kind && b.role == role && b.binding == at;
    });
    if (it == module.bindings.end())
        throw Error{"unsupported_metal_compiled_binding_layout", offset, 0, 0, "renderer"};
    return *it;
}

void bind_stage(id<MTLDevice> device, id<MTLRenderCommandEncoder> encoder,
                const StageResources& resources, bool vertex, std::size_t offset) {
    const auto bytes = [&](const auto& payload, NSUInteger index) {
        if (vertex) [encoder setVertexBytes:payload.data() length:sizeof(payload) atIndex:index];
        else [encoder setFragmentBytes:payload.data() length:sizeof(payload) atIndex:index];
    };
    bytes(resources.push, 0);
    bytes(resources.sizes, 25);
    for (size_t i = 0; i < resources.buffers.size(); ++i) {
        const auto payload = resources.buffers[i];
        auto buffer = [device newBufferWithBytes:payload.data() length:payload.size() options:MTLResourceStorageModeShared];
        if (!buffer) throw Error{"compiled_metal_storage_allocation", offset, 0, 0, "renderer"};
        if (vertex) [encoder setVertexBuffer:buffer offset:0 atIndex:i + 1];
        else [encoder setFragmentBuffer:buffer offset:0 atIndex:i + 1];
    }
}

}

CompiledDraw read_compiled_draw(std::span<const uint8_t> capture, const char* const paths[4]) {
    @autoreleasepool {
        const auto hash = digest(capture);
        auto vertex = stage(hash, CompiledStage::vertex, paths[0], paths[1]);
        auto fragment = stage(hash, CompiledStage::fragment, paths[2], paths[3]);
        if (vertex.queue != fragment.queue || vertex.sequence != fragment.sequence ||
            vertex.offset != fragment.offset || vertex.first_vertex != fragment.first_vertex ||
            vertex.vertex_count != fragment.vertex_count)
            fail("compiled_stage_draw_mismatch");
        if (vertex.module.runtime_abi != fragment.module.runtime_abi)
            fail("compiled_stage_abi_mismatch");
        return {vertex.queue, vertex.sequence, vertex.offset, vertex.first_vertex, vertex.vertex_count,
                std::move(vertex.module), std::move(fragment.module)};
    }
}

int replay_compiled_draw(const CompiledDraw& compiled, const SubmissionCapture& capture,
                         const char* const metal_paths[2], bool pixels) {
    const auto bound = bind_compiled_draw(compiled, capture);
    const auto& draw = bound.draw;
    const auto target = tiled_target(draw);
    const auto reject = [&](const char* reason) {
        return Error{reason, draw.offset, 0, 0, "renderer"};
    };
    if (compiled.vertex.physical_addresses || compiled.fragment.physical_addresses ||
        compiled.vertex.physical_address_abi || compiled.fragment.physical_address_abi)
        throw reject("unsupported_metal_physical_address_abi");
    if (!metal_paths) throw reject("unsupported_metal_compiled_pipeline");
    if (compiled.vertex.runtime_abi != 14 || compiled.fragment.runtime_abi != 14)
        throw reject("unsupported_metal_compiled_runtime_abi");

    @autoreleasepool {
        const auto lib = read(metal_paths[0]);
        const auto meta = read(metal_paths[1]);
        const auto manifest = object([NSJSONSerialization JSONObjectWithData:
            [NSData dataWithBytes:meta.data() length:meta.size()] options:0 error:nil]);
        if (word(manifest[@"version"]) != 1 || ![@"discrete" isEqual:manifest[@"binding_layout"]])
            fail("unsupported_metal_translation_manifest");
        if (![digest(lib) isEqual:manifest[@"metallib_sha256"]] ||
            ![digest(compiled.vertex.spirv) isEqual:manifest[@"vertex_spirv_sha256"]] ||
            ![digest(compiled.fragment.spirv) isEqual:manifest[@"fragment_spirv_sha256"]])
            fail("metal_translation_hash_mismatch");
        if (!compiled.vertex.specialization.empty() || !compiled.fragment.specialization.empty())
            throw reject("unsupported_metal_compiled_specialization");

        const auto context = [&](Word reg) {
            const auto explicit_value = draw.get(reg);
            if (explicit_value) return *explicit_value;
            if (bound.reset_state != 0) throw reject("unknown_compiled_fixed_function_state");
            return Word{0};
        };
        if ((context(0xa200) & 0xf) || (context(0xa205) & ~Word{4}) ||
            (context(0xa292) & 1) || (context(0xa204) & 0x0c000000))
            throw reject("unsupported_compiled_fixed_function_state");
        const auto raster = resolve_raster(draw, target.width, target.height,
            bound.reset_state == 0 ? WindowOffset::verified_reset_zero : WindowOffset::unknown);
        const auto write_mask = resolve_write_mask(draw);
        std::vector<Snapshot> snapshots;
        for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
        const PrimitiveViews views(draw, snapshots, FramePolicy::generic);
        const auto vertices = views.checked_vertices();
        const auto descriptors = resource_range(views.vertex_descriptor_address(), 32, snapshots);
        if (compiled.vertex.vertex_attributes.size() != 2)
            throw reject("unsupported_metal_compiled_vertex_layout");

        auto vertex_descriptor = [MTLVertexDescriptor vertexDescriptor];
        for (const auto& attr : compiled.vertex.vertex_attributes) {
            if (attr.location > 1 || attr.components != 4 || attr.format_components != 4 ||
                attr.fetch_index || std::memcmp(descriptors.data() + attr.location * 16,
                                               attr.guest_descriptor.data(), 16) != 0)
                throw reject("compiled_vertex_layout_mismatch");
            auto attribute = vertex_descriptor.attributes[attr.location];
            attribute.format = attr.location ? MTLVertexFormatUChar4Normalized : MTLVertexFormatFloat4;
            attribute.offset = attr.location * 16;
            attribute.bufferIndex = 3;
        }
        vertex_descriptor.layouts[3].stride = vertices.stride;
        vertex_descriptor.layouts[3].stepFunction = MTLVertexStepFunctionPerVertex;

        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::cerr << "reason=metal_unavailable stage=renderer packet_word_offset=" << draw.offset << '\n';
            return 77;
        }

        auto library_bytes = dispatch_data_create(lib.data(), lib.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        NSError* error = nil;
        auto library = [device newLibraryWithData:library_bytes error:&error];
        if (!library) throw reject("compiled_metal_library_failed");
        auto descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexDescriptor = vertex_descriptor;
        descriptor.vertexFunction = [library newFunctionWithName:@"vertex_main"];
        descriptor.fragmentFunction = [library newFunctionWithName:@"fragment_main"];
        if (!descriptor.vertexFunction || !descriptor.fragmentFunction)
            throw reject("compiled_metal_entry_missing");
        descriptor.rasterSampleCount = 1;
        auto color = descriptor.colorAttachments[0];
        color.pixelFormat = MTLPixelFormatRGBA8Unorm;
        configure_blend(color, raster.blend);
        if (write_mask == 14) color.writeMask = MTLColorWriteMaskGreen | MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        if (!pipeline) throw reject("compiled_metal_pipeline_failed");
        std::cerr << "pipeline_created=true width=" << target.width << " height=" << target.height
                  << " queue=" << capture.queue_id << " sequence=" << capture.sequence
                  << " packet_word_offset=" << draw.offset << '\n';
        if (!pixels) return 0;
        if (raster.first_vertex || compiled.vertex.bindings.size() != 1 || compiled.fragment.bindings.size() != 3)
            throw reject("unsupported_metal_compiled_binding_layout");
        const FillBatch fills(capture, FillScope::initial, FramePolicy::generic);
        const auto vertex_resources = stage_resources(compiled.vertex,
            binding(compiled.vertex, CompiledBindingKind::storage_buffer, CompiledBindingRole::guest_buffers, 0, draw.offset),
            snapshots, fills, {views.viewport_buffer(), views.dimensions_buffer()}, draw.offset);
        const auto fragment_resources = stage_resources(compiled.fragment,
            binding(compiled.fragment, CompiledBindingKind::storage_buffer, CompiledBindingRole::guest_buffers, 65, draw.offset),
            snapshots, fills, {parameter_buffer(draw), phase_buffer(draw)}, draw.offset);

        const auto& image_binding = binding(compiled.fragment, CompiledBindingKind::sampled_image, CompiledBindingRole::guest_images, 68, draw.offset);
        const auto& sampler_binding = binding(compiled.fragment, CompiledBindingKind::sampler, CompiledBindingRole::guest_samplers, 122, draw.offset);
        std::array<Word,8> image{};
        std::array<Word,4> sampling{};
        if (image_binding.count != 1 || sampler_binding.count != 1 ||
            image_binding.guest_descriptor.size() != image.size() ||
            sampler_binding.guest_descriptor.size() != sampling.size())
            throw reject("unsupported_metal_compiled_image_layout");
        for (Word i = 0; i < image.size(); ++i) image[i] = draw.require(0x2c0c + i);
        for (Word i = 0; i < sampling.size(); ++i) sampling[i] = draw.require(0x2c14 + i);
        if (!std::ranges::equal(image, image_binding.guest_descriptor) ||
            !std::ranges::equal(sampling, sampler_binding.guest_descriptor))
            throw reject("compiled_image_metadata_mismatch");
        const auto sampled = tiled_image(image, sampling);

        const auto inputs = first_draw_inputs(capture);
        if (inputs.draw_offset != draw.offset || !inputs.surface_history_valid)
            throw reject("compiled_draw_surface_history_unavailable");
        const auto initialized = [&](const auto& surface, FirstDrawDependencyKind kind) {
            const auto dep = std::ranges::find_if(inputs.dependencies, [&](const auto& entry) {
                return entry.kind == kind && entry.address == surface.address && entry.bytes == surface.size;
            });
            if (dep == inputs.dependencies.end() || !dep->produced_by_fill || !dep->producer_offset ||
                !dep->surface_version)
                throw reject("compiled_draw_surface_not_initialized");
            return SurfaceState{surface.address, *dep->surface_version, SurfaceWriter::clear,
                                *dep->producer_offset};
        };
        const auto target_fill = initialized(target, FirstDrawDependencyKind::target);
        const auto sampled_fill = initialized(sampled, FirstDrawDependencyKind::sampled_image);
        auto queue = [device newCommandQueue];
        auto commands = [queue commandBuffer];
        if (!commands) throw reject("compiled_metal_command_buffer_failed");
        FillRenderer fill_renderer;
        FillEncoder fills_encoder;
        if (fills_encoder.prepare(fill_renderer, commands, fills) ||
            fills_encoder.group(0, fills.dispatches()))
            throw reject("compiled_ordered_fill_failed");

        const auto texture = [&](const TiledSurface& surface) {
            auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                        width:surface.width height:surface.height mipmapped:NO];
            td.storageMode = MTLStorageModeShared;
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            auto result = [device newTextureWithDescriptor:td];
            if (!result) throw reject("compiled_metal_texture_allocation");
            return result;
        };
        auto target_texture = texture(target);
        auto sampled_texture = texture(sampled);
        auto blit = [commands blitCommandEncoder];
        if (!blit) throw reject("compiled_metal_blit_failed");
        const auto initialize = [&](const TiledSurface& surface, size_t producer, id<MTLTexture> dst) {
            for (size_t i = 0; i < fills.dispatches(); ++i) {
                const auto step = fills.step(i);
                if (step.offset != producer || step.extent.address != surface.address) continue;
                surface.check_clear(step.extent, step.expected);
                const auto src = fills_encoder.destinations().at(step.slot).buffer;
                const auto pitch = surface.width * 4u;
                [blit copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:pitch
                        sourceBytesPerImage:pitch * surface.height
                        sourceSize:MTLSizeMake(surface.width,surface.height,1)
                        toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
                return;
            }
            throw reject("compiled_draw_surface_producer_mismatch");
        };
        initialize(target, target_fill.offset, target_texture);
        initialize(sampled, sampled_fill.offset, sampled_texture);
        [blit endEncoding];

        auto sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest;
        sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        auto sampler = [device newSamplerStateWithDescriptor:sd];
        auto vertex_data = [device newBufferWithBytes:vertices.bytes.data() length:vertices.bytes.size()
                                            options:MTLResourceStorageModeShared];
        auto visibility = [device newBufferWithLength:sizeof(uint64_t) options:MTLResourceStorageModeShared];
        if (!sampler || !vertex_data || !visibility) throw reject("compiled_metal_draw_resources");
        *static_cast<uint64_t*>(visibility.contents) = 0;
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target_texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.visibilityResultBuffer = visibility;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) throw reject("compiled_metal_render_encoder");
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBuffer:vertex_data offset:0 atIndex:3];
        bind_stage(device, encoder, vertex_resources, true, draw.offset);
        bind_stage(device, encoder, fragment_resources, false, draw.offset);
        [encoder setFragmentTexture:sampled_texture atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        [encoder setViewport:MTLViewport{raster.x,raster.y,raster.width,raster.height,0,1}];
        [encoder setScissorRect:MTLScissorRect{raster.left,raster.top,raster.scissor_width,raster.scissor_height}];
        [encoder setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
        const auto topology = raster.topology == PrimitiveTopology::line_list ? MTLPrimitiveTypeLine : MTLPrimitiveTypeTriangle;
        [encoder drawPrimitives:topology vertexStart:0 vertexCount:raster.vertex_count];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) throw reject("compiled_metal_execution_failed");
        std::vector<uint8_t> rgba(size_t(target.width) * target.height * 4);
        [target_texture getBytes:rgba.data() bytesPerRow:target.width * 4
                    fromRegion:MTLRegionMake2D(0,0,target.width,target.height) mipmapLevel:0];
        std::cout.write(reinterpret_cast<const char*>(rgba.data()), rgba.size());
        if (!std::cout.flush()) throw reject("compiled_metal_output_failed");
        const bool covered = *static_cast<const uint64_t*>(visibility.contents) != 0;
        std::cerr << "completed=true coverage=" << (covered ? "true" : "false")
                  << " bytes=" << rgba.size() << " target_before_version=" << target_fill.version
                  << " target_before_offset=" << target_fill.offset
                  << " sampled0_version=" << sampled_fill.version << " sampled0_offset=" << sampled_fill.offset
                  << " presented=false\n";
        return 0;
    }
}
}
