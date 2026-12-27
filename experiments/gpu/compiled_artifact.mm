#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <CommonCrypto/CommonDigest.h>
#include <map>

#include "compiled_artifact.hpp"
#include "indexed_texture_lease.hpp"
#include "indexed_library_cache.hpp"
#include "indexed_compute_texture.hpp"
#include "gpu/indexed_compute_image.hpp"
#include "gpu/indexed_grid_proof.hpp"
#include "scoped_mip.hpp"
#include "gpu/indexed_raster.hpp"
#include "gpu/indexed_query.hpp"
#include "gpu/indexed_mesh_resources.hpp"
#include "gpu/indexed_mesh_targets.hpp"
#include "indexed_attachment.hpp"
#include "gpu/indexed_streams.hpp"
#include "gpu/indexed_surface.hpp"
#include "gpu/indexed_bc7.hpp"
#include "gpu/indexed_mip.hpp"
#include "gpu/indexed_r16_mip.hpp"
#include "gpu/indexed_bgra.hpp"
#include "gpu/indexed_data_image.hpp"
#include "gpu/indexed_z16.hpp"
#include "gpu/indexed_unorm_array.hpp"
#include "gpu/indexed_small_texture.hpp"
#include "gpu/indexed_stage_resources.hpp"
#include "gpu/indexed_sampled_volume.hpp"
#include "gpu/indexed_packed_volume.hpp"
#include "gpu/indexed_sampler_constants.hpp"
#include "gpu/indexed_sampler_state.hpp"
#include "realtime_surface_write.hpp"
#include "realtime_light_mask.hpp"
#include "native_metal_stage.hpp"
#include "realtime_tiled_readback.hpp"
#include "realtime_upload.hpp"
#include "realtime_zero.hpp"
#include "gpu/tiled.hpp"
#include "gpu/guest_surface_write.hpp"
#include "gpu/metal/metal_blend.hpp"
#include "gpu/metal/compiled_sampling.hpp"
#include "gpu/metal/tiled_formats.hpp"
#include "gpu/primitive_views.hpp"
#include "gpu/storage_guard.hpp"
#include "gpu/first_draw_inputs.hpp"
#include "gpu/metal/ordered_frame.hpp"
#include "gpu/metal/observed_batch.hpp"

#include <iostream>

#include <bit>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <tuple>

namespace ps5::gpu {
namespace {

[[noreturn]] void fail(const char* reason) {
    throw Error{reason, 0, 0, 0, "artifact"};
}

// A foreground restore and a preload can run concurrently. Scope tracking
// to the synchronous importer and restore the previous slot on exceptions.
thread_local ArtifactReadSet* recording = nullptr;
struct RecordImport {
    ArtifactReadSet* previous = recording;
    explicit RecordImport(ArtifactReadSet* files) { recording = files; }
    ~RecordImport() { recording = previous; }
};

auto content_hash(std::span<const uint8_t> bytes) {
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> hash;
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), hash.data());
    return hash;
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
    if (recording) {
        auto hash = content_hash(bytes);
        auto [it, inserted] = recording->files.try_emplace(path, hash);
        if (!inserted && it->second != hash) fail("realtime_shader_changed_during_import");
    }
    return bytes;
}

NSString* digest(std::span<const uint8_t> bytes) {
    constexpr char digits[] = "0123456789abcdef";
    char text[2 * CC_SHA256_DIGEST_LENGTH];
    size_t n = 0;
    for (unsigned char b : content_hash(bytes)) {
        text[n++] = digits[b >> 4];
        text[n++] = digits[b & 15];
    }
    return [[NSString alloc] initWithBytes:text length:n encoding:NSASCIIStringEncoding];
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
            // Mesh packs use PhysicalStorageBuffer64 via the bounded
            // page table. Other stage owners retain their own ABI gate.
            if (stage == CompiledStage::mesh && spirv[i+1] != 5348)
                fail("invalid_mesh_address_model");
            physical |= spirv[i + 1] != 0;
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
    std::vector<bool> image_active, sampler_active, buffer_active, flat_active;
};

StageInput stage(NSString* capture_hash, CompiledStage expected, const char* spv,
                 const char* json, NSString* reflection_hash = nil,
                 std::optional<Word> guarded_storage_element = std::nullopt,
                 const IndexedDrawStep* indexed = nullptr,
                 std::optional<IndexedStreamPosition> position = {},
                 NSDictionary* __strong* grid_fields = nullptr) {
    const auto metadata = read(json);
    if (reflection_hash && ![digest(metadata) isEqual:reflection_hash])
        fail("compiled_storage_proof_reflection_mismatch");
    const auto code = read(spv);
    NSData* data = [NSData dataWithBytes:metadata.data() length:metadata.size()];
    const auto fields = object([NSJSONSerialization JSONObjectWithData:data options:0 error:nil]);
    if (word(fields[@"version"]) != 2) fail("unsupported_compiled_metadata_version");
    if ((expected == CompiledStage::compute) != (grid_fields != nullptr)) fail("invalid_compiled_stage_entry");
    const auto name = grid_fields ? @"compute" : expected == CompiledStage::vertex ? @"vertex" :
                      expected == CompiledStage::mesh ? @"mesh" : @"fragment";
    if (![name isEqual:fields[@"stage"]] || ![@"main" isEqual:fields[@"entry_point"]])
        fail("invalid_compiled_stage_entry");
    if (![capture_hash isEqual:fields[@"capture_sha256"]]) fail("compiled_draw_capture_mismatch");
    if (![digest(code) isEqual:fields[@"spirv_sha256"]]) fail("compiled_module_hash_mismatch");
    const auto draw = object(grid_fields ? fields[@"dispatch"] : fields[@"draw"]);
    StageInput input{};
    if (fields[@"buffer_active"] && expected != CompiledStage::mesh) {
        if (!indexed || !reflection_hash || fields[@"flat_active"] ||
            (expected != CompiledStage::vertex && expected != CompiledStage::fragment))
            fail("invalid_indexed_buffer_activity");
        input.buffer_active = flags(fields[@"buffer_active"]);
        if (input.buffer_active.empty() || std::ranges::find(input.buffer_active,false) == input.buffer_active.end())
            fail("invalid_indexed_buffer_activity");
    } else if (fields[@"buffer_active"] || fields[@"flat_active"]) {
        if (!indexed || expected != CompiledStage::mesh || !reflection_hash ||
            !fields[@"buffer_active"] || !fields[@"flat_active"])
            fail("invalid_mesh_activity");
        input.buffer_active = flags(fields[@"buffer_active"]);
        input.flat_active = flags(fields[@"flat_active"]);
        if (input.buffer_active.empty() || input.flat_active.empty()) fail("invalid_mesh_activity");
    }
    if (fields[@"image_active"] || fields[@"sampler_active"]) {
        if (!indexed || expected != CompiledStage::fragment || !reflection_hash ||
            !fields[@"image_active"] || !fields[@"sampler_active"])
            fail("invalid_fragment_activity");
        input.image_active = flags(fields[@"image_active"]);
        input.sampler_active = flags(fields[@"sampler_active"]);
        if (input.image_active.empty()) fail("invalid_fragment_activity");
    }
    input.queue = word(draw[@"queue"]);
    input.sequence = word(draw[@"sequence"]);
    input.offset = word(draw[@"packet_word_offset"]);
    if (indexed || grid_fields) {
        if (position) {
            if (integer(draw[@"segment_address"], (Address{1} << 48)-1) != position->segment ||
                word(draw[@"ordinal"]) != position->ordinal ||
                CFNumberIsFloatType((__bridge CFNumberRef)draw[@"segment_address"]) ||
                CFNumberIsFloatType((__bridge CFNumberRef)draw[@"ordinal"]))
                fail("indexed_segment_identity");
        } else if (draw[@"segment_address"] || draw[@"ordinal"]) {
            fail("unexpected_indexed_segment");
        }
    }
    if (grid_fields) {
        *grid_fields = fields;
    } else if (indexed) {
        const auto& p = indexed->indices;
        if (input.offset != p.draw_offset || word(draw[@"instance_count"]) != p.instances ||
            integer(draw[@"index_address"],UINT64_MAX) != p.address || word(draw[@"index_width"]) != p.width ||
            word(draw[@"index_count"]) != p.count || word(draw[@"first_index"]) != p.first ||
            word(draw[@"base_vertex"]) != register_value(indexed->registers,0xc24a))
            fail("indexed_packet_identity");
        input.first_vertex = word(draw[@"minimum_vertex"]);
        input.vertex_count = word(draw[@"maximum_vertex"]);
    } else {
        input.first_vertex = word(draw[@"first_vertex"]);
        input.vertex_count = word(draw[@"vertex_count"]);
    }
    auto& module = input.module;
    module.stage = expected;
    module.guest_entry = integer(fields[@"guest_entry"], (Address{1} << 48) - 1);
    module.runtime_abi = word(fields[@"runtime_abi_version"]);
    module.physical_address_abi = word(fields[@"bda_abi_version"]);
    module.push_offset = word(fields[@"push_constant_offset_bytes"]);
    if (id count = fields[@"runtime_image_count"]) module.runtime_image_count = word(count);
    if (id offset = fields[@"memory_offset_dword"]) module.memory_offset_dword = word(offset);
    if (id count = fields[@"shader_data_dwords"]) module.shader_data_dwords = word(count);
    if (id registers = fields[@"shader_data_user_words"]) module.shader_data_user_words = words(registers);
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
        if (expected == CompiledStage::mesh) {
            const auto reads = flags(b[@"buffer_read"]);
            // Static shader reads include inactive table entries. The runtime
            // activity proof is checked separately against each descriptor.
            const auto slots = input.buffer_active.empty() ? 4u : input.buffer_active.size();
            if (reads.size() != (role == CompiledBindingRole::guest_buffers ? slots : 0) ||
                !std::ranges::all_of(reads,[](bool read) { return read; }))
                fail("invalid_mesh_buffer_reads");
        }
        if (kind > CompiledBindingKind::sampler || role > CompiledBindingRole::image_storage_table)
            fail("invalid_compiled_binding");
        CompiledBinding entry{word(b[@"set"]), word(b[@"binding"]), kind, role,
                              word(b[@"count"]), boolean(b[@"read_only"]), words(b[@"guest_descriptor"]),
                              words(b[@"buffer_extent"]), words(b[@"buffer_read_bound"]),
                              flags(b[@"buffer_written"]), flags(b[@"buffer_atomic"]), {}, std::nullopt};
        if (id shape = b[@"image_shape"]) entry.image_shape = word(shape);
        if (id samplers = b[@"image_samplers"])
            for (id mask in array(samplers, 64)) entry.image_samplers.push_back(integer(mask, UINT64_MAX));
        if (!entry.count || !slots.emplace(entry.descriptor_set, entry.binding).second)
            fail("invalid_compiled_binding");
        module.bindings.push_back(std::move(entry));
    }
    if (indexed && indexed->indices.automatic && expected == CompiledStage::vertex && !fields[@"vertex_attributes"])
        fail("missing_compiled_vertex_attributes");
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
    if (guarded_storage_element) {
        const size_t push_index = size_t(module.memory_offset_dword) * sizeof(Word) + *guarded_storage_element;
        if (module.runtime_abi != 14 || module.push_offset || !fields[@"memory_offset_dword"] ||
            push_index >= module.push_constants.size() || module.push_constants[push_index] != 0)
            fail("compiled_storage_proof_push_offset_mismatch");
    }
    return input;
}
template<size_t Count> struct StageBindings {
    std::array<uint8_t,128> push{};
    std::array<Word,Count+1> sizes{};
    std::array<std::span<const uint8_t>, Count> buffers;
    size_t buffer_count{};
    std::span<const Word> shader_data;
    Word storage_base = 1;
    Word shader_data_index = 1;
    Word size_table = 25;
};

using StageResources = StageBindings<2>;

StageResources stage_resources(const CompiledModule& module, const CompiledBinding& storage,
                               std::span<const Snapshot> snapshots, const FillBatch& fills,
                               const std::array<Float4Buffer,2>& guest_buffers, std::size_t offset,
                               const metal::ReplayWrites* writes = nullptr) {
    const auto checked_reads = [](const std::vector<bool>& flags) {
        return flags.size() == 2 && std::ranges::none_of(flags, std::identity{});
    };
    if (storage.descriptor_set || storage.kind != CompiledBindingKind::storage_buffer ||
        storage.role != CompiledBindingRole::guest_buffers ||
        storage.count != 2 || storage.guest_descriptor.size() != 8 ||
        storage.buffer_extent.size() != 2 || storage.buffer_read_bound.size() != 2 ||
        !checked_reads(storage.buffer_written) || !checked_reads(storage.buffer_atomic) ||
        module.push_offset || module.push_constants.empty() || module.push_constants.size() > 128)
        throw Error{"unsupported_metal_compiled_storage", offset, 0, 0, "renderer"};

    StageResources result{};
    std::ranges::copy(module.push_constants, result.push.begin());
    result.buffer_count = storage.count;
    for (size_t i = 0; i < result.buffer_count; ++i) {
        const auto* d = storage.guest_descriptor.data() + 4 * i;
        const Address address = d[0] | (Address(d[1] & 0xffff) << 32);
        if (d[1] >> 16 != 16 || d[3] != 0 || d[2] != guest_buffers[i].records() ||
            address != guest_buffers[i].address())
            throw Error{"compiled_storage_descriptor_mismatch", offset, 0, 0, "renderer"};
        const auto extent = storage.buffer_extent[i];
        if (!extent || extent % 4 || extent > Address(d[2]) * 16 || storage.buffer_read_bound[i] != extent)
            throw Error{"unsupported_compiled_storage_extent", offset, address, extent, "resource"};
        for (size_t slot = 0; slot < fills.destinations(); ++slot)
            if (fill_overlaps(fills.extent(slot), address, extent))
                throw Error{"compiled_storage_fill_alias", offset, address, extent, "resource"};
        if (writes) writes->require_unchanged(address, extent, offset);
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

struct DrawUpload {
    id<MTLBuffer> buffer;
    NSUInteger offset{};
};

class DrawUploads {
public:
    bool compact{};
    void begin_frame() {
        next = 0;
        tried = false;
    }

    DrawUpload copy(id<MTLDevice> device, std::span<const uint8_t> bytes, size_t prefix) {
        // A buffer binding must be aligned for both constant and device
        // address spaces. Each draw gets a distinct range until GPU retirement.
        constexpr size_t capacity = 4u * 1024 * 1024;
        // Only the fixed-function vertex stream has a nonzero prefix.
        // vertexStart is unchanged, including the guest vertex ID.
        const auto offset = realtime_detail::upload_offset(next, compact ? prefix : 0);
        const auto length = prefix + bytes.size();
        if (offset <= capacity && length <= capacity - offset) {
            if (!buffer && !tried) {
                tried = true;
                buffer = [device newBufferWithLength:capacity options:MTLResourceStorageModeShared];
            }
            if (buffer) {
                std::memcpy(static_cast<uint8_t*>(buffer.contents) + offset + prefix, bytes.data(), bytes.size());
                next = offset + length;
                return {buffer, offset};
            }
        }
        return standalone(device, bytes, prefix);
    }

    static DrawUpload standalone(id<MTLDevice> device, std::span<const uint8_t> bytes, size_t prefix) {
        auto buffer = prefix ?
            [device newBufferWithLength:prefix + bytes.size() options:MTLResourceStorageModeShared] :
            [device newBufferWithBytes:bytes.data() length:bytes.size() options:MTLResourceStorageModeShared];
        if (buffer && prefix)
            std::memcpy(static_cast<uint8_t*>(buffer.contents) + prefix, bytes.data(), bytes.size());
        return {buffer, 0};
    }

private:
    id<MTLBuffer> buffer;
    size_t next{};
    bool tried{};
};

template<size_t Count>
void bind_stage(id<MTLDevice> device, id<MTLRenderCommandEncoder> encoder,
                const StageBindings<Count>& resources, bool vertex, std::size_t offset, DrawUploads* uploads) {
    const auto upload = [&](std::span<const uint8_t> payload) {
        return uploads ? uploads->copy(device, payload, 0) : DrawUploads::standalone(device, payload, 0);
    };
    const auto bytes = [&](const auto& payload, NSUInteger index) {
        if (vertex) [encoder setVertexBytes:payload.data() length:sizeof(payload) atIndex:index];
        else [encoder setFragmentBytes:payload.data() length:sizeof(payload) atIndex:index];
    };
    if (resources.shader_data.empty()) {
        bytes(resources.push, 0);
    } else {
        const auto data = upload({reinterpret_cast<const uint8_t*>(resources.shader_data.data()),
                                  resources.shader_data.size_bytes()});
        if (!data.buffer) throw Error{"compiled_metal_shader_data_allocation", offset, 0, 0, "renderer"};
        [encoder setFragmentBuffer:data.buffer offset:data.offset atIndex:resources.shader_data_index];
    }
    bytes(resources.sizes, resources.size_table);
    for (size_t i = 0; i < resources.buffer_count; ++i) {
        const auto payload = resources.buffers[i];
        // A disabled resource has logical length zero. Bind inert storage
        // so Metal receives a valid argument even for an untaken branch.
        const std::array<uint8_t,16> inactive{};
        const auto [buffer, buffer_offset] = upload(payload.empty() ?
            std::span<const uint8_t>(inactive) : payload);
        const auto index = resources.storage_base + i;
        if (!buffer || resources.sizes[index] != payload.size())
            throw Error{"compiled_metal_storage_allocation", offset, 0, 0, "renderer"};
        if (vertex) [encoder setVertexBuffer:buffer offset:buffer_offset atIndex:index];
        else [encoder setFragmentBuffer:buffer offset:buffer_offset atIndex:index];
    }
}


std::vector<uint8_t> load_translation(const CompiledDraw& compiled, const char* const metal_paths[2]) {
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
    return lib;
}

struct PreparedPipeline {
    id<MTLRenderPipelineState> pipeline;
    BufferView vertices;
    RasterState raster;
};

using ReplayClock = std::chrono::steady_clock;
uint64_t elapsed_us(ReplayClock::time_point since) {
    return std::chrono::duration_cast<std::chrono::microseconds>(ReplayClock::now() - since).count();
}

struct PackedBuffer { id<MTLBuffer> metal; };
struct CompletionBytes {
    std::shared_ptr<PackedBuffer> packed;
    id<MTLBuffer> tiled_flip;
    // When a completion is held, keep its fill allocations out of the
    // reusable pool just like the packed and tiled output buffers.
    std::unique_ptr<FillRenderer> leased_fills;
    std::vector<std::vector<uint8_t>> resources;
};

enum class PipelineVariant { normal, alpha_only, mask_coverage };

struct ReplayCache {
    LightMaskCheck light_mask;
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLTexture> zero_texture = metal::compiled_null_texture(device);
    FillRenderer fills;
    DrawUploads uploads;
    id<MTLBuffer> initial_upload;
    explicit ReplayCache(bool optimize = false) : optimized(optimize) {
        archive.configure(device, std::getenv("PS5_RT_PIPELINE_ARCHIVE"),
                          std::getenv("PS5_RT_CAPTURE_PIPELINES"));
    }
    const bool optimized;
    static bool enabled(const char* name) {
        const char* value = std::getenv(name);
        return value && std::string_view(value) == "1";
    }
    const bool variants = optimized && enabled("PS5_RT_RENDER_16MS");
    const bool inline_stages = variants && enabled("PS5_RT_SHADER_SPECIALIZATION");
    const bool zero_modulation = variants && enabled("PS5_RT_ZERO_MODULATION");
    const bool composition = variants && enabled("PS5_RT_COMPOSITION_OPT");
    enum class Shader { original, terminal, inlined, zero };
    struct Pipeline {
        id<MTLRenderPipelineState> state;
        Shader shader;
    };
    uint64_t terminal_draws{}, inline_draws{}, zero_draws{};
    void count(Shader shader) {
        terminal_draws += shader == Shader::terminal;
        inline_draws += shader == Shader::inlined;
        zero_draws += shader == Shader::zero;
    }
    realtime_detail::PipelineArchive archive;
    RealtimeTiledReadback tiler;
    // Retain only CPU snapshots of read-only sampled textures. Never trust
    // the guest address as evidence that bytes survived the last frame.
    std::map<Address, std::vector<uint8_t>> sampled_bytes;
    std::map<CompiledSampler, id<MTLSamplerState>> samplers;
    std::map<Address, id<MTLTexture>> textures;
    Address previous_flip{};
    std::shared_ptr<CompletionBytes> completion_bytes;
    // One producer plus two asynchronous display leases. Guest payloads
    // are separate and can be reused immediately after retirement.
    std::array<std::shared_ptr<PackedBuffer>, 3> display_pool{};

    using PipelineKey = std::tuple<MTLPixelFormat, size_t, Word, Word, PipelineVariant, std::string>;
    struct Program {
        id<MTLLibrary> library;
        id<MTLFunction> vertex, fragment;
        std::map<PipelineKey, Pipeline> pipelines;
        std::string identity, fragment_id;
        std::vector<Word> last_fragment;
        std::vector<Word> guarded_spirv;
        std::vector<Word> null_sampling_spirv;
        Word guarded_element{};
    };
    using LibraryBytes = realtime_detail::LibraryBytes;
    std::map<LibraryBytes, Program, std::owner_less<>> programs;
    size_t program_bytes{}, pipeline_count{};

    void begin_frame() {
        terminal_draws = inline_draws = zero_draws = 0;
        uploads.compact = optimized;
        uploads.begin_frame();
        // The previous frame has retired. Bound retention even when the
        // selected title changes libraries or creates new fixed-function states.
        if (program_bytes > 64u * 1024 * 1024 || pipeline_count > 512) {
            programs.clear();
            program_bytes = pipeline_count = 0;
        }
    }

    Program& program_for(const LibraryBytes& library) {
        auto [entry, inserted] = programs.try_emplace(library);
        if (inserted) program_bytes += library->size();
        return entry->second;
    }

    bool verify_storage_guard(const LibraryBytes& library, std::span<const Word> spirv, Word element) {
        // A single Metal library can be shared by several source modules.
        // Reuse this proof only for the exact original words and element.
        auto& program = program_for(library);
        if (program.guarded_element == element && !program.guarded_spirv.empty() &&
            std::ranges::equal(program.guarded_spirv, spirv))
            return true;
        if (!guarded_storage_load_count(spirv, 0, 65, element, 0)) return false;
        program_bytes -= program.guarded_spirv.size() * sizeof(Word);
        program.guarded_spirv.assign(spirv.begin(), spirv.end());
        program.guarded_element = element;
        program_bytes += spirv.size_bytes();
        return true;
    }

    bool verify_null_sampling(const LibraryBytes& library, std::span<const Word> spirv) {
        auto& verified = program_for(library).null_sampling_spirv;
        // A library can be shared by variants with different source words.
        if (!verified.empty() && std::ranges::equal(verified, spirv)) return true;
        if (!supports_compiled_null_sampling(spirv)) return false;
        program_bytes -= verified.size() * sizeof(Word);
        verified.assign(spirv.begin(), spirv.end());
        program_bytes += spirv.size_bytes();
        return true;
    }

    id<MTLTexture> texture(Address address, MTLPixelFormat format, Word width, Word height,
                           MTLTextureUsage usage, MTLStorageMode storage = MTLStorageModeShared) {
        auto& texture = textures[address];
        if (texture && texture.pixelFormat == format && texture.width == width &&
            texture.height == height && texture.usage == usage && texture.storageMode == storage)
            return texture;
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                         width:width height:height mipmapped:NO];
        desc.storageMode = storage;
        desc.usage = usage;
        sampled_bytes.erase(address);
        texture = [device newTextureWithDescriptor:desc];
        return texture;
    }

    id<MTLSamplerState> sampler(CompiledSampler mode) {
        auto& sampler = samplers[mode];
        if (!sampler) sampler = metal::compiled_sampler(device, mode);
        return sampler;
    }
};

PreparedPipeline prepare_pipeline(id<MTLDevice> device, const CompiledDraw& compiled, const CommandEvent& draw,
                                  Word reset_state, TiledSurface target, const PrimitiveViews& views,
                                  std::span<const Snapshot> snapshots, std::span<const uint8_t> lib,
                                  bool after_suspend = false, ReplayCache* cache = nullptr,
                                  const ReplayCache::LibraryBytes& stable_library = {},
                                  PipelineVariant variant = PipelineVariant::normal, bool composition = false,
                                  bool specialize = false, bool nearest_linear = false) {
    const auto reject = [&](const char* reason) {
        return Error{reason, draw.offset, 0, 0, "renderer"};
    };
    const auto context = [&](Word reg) {
        const auto explicit_value = draw.get(reg);
        if (explicit_value) return *explicit_value;
        if (reset_state == 0) return Word{0};
        // AnyPS5 7251c7a8 erases queue 0's register state after SuspendPoint.
        // QueueState.hpp::BuildInitialContextRegisters defines these exact
        // defaults. Do not model absent SH data or unlisted context registers.
        if (after_suspend) {
            switch (reg) {
            case 0xa200:
            case 0xa204:
            case 0xa205: return Word{0};
            case 0xa292: return Word{2};
            }
        }
        throw reject("unknown_compiled_fixed_function_state");
    };
    if ((context(0xa200) & 0xf) || (context(0xa205) & ~Word{4}) ||
        (context(0xa292) & 1) || (context(0xa204) & 0x0c000000))
        throw reject("unsupported_compiled_fixed_function_state");
    const auto raster = resolve_raster(draw, target.width, target.height,
        reset_state == 0 || after_suspend ? WindowOffset::verified_reset_zero : WindowOffset::unknown,
        FramePolicy::generic);
    const auto target_mask = draw.require(0xa08e);
    const auto shader_mask = draw.require(0xa08f);
    if ((target_mask | shader_mask) & ~Word{15}) throw reject("unsupported_compiled_color_mask");
    const auto write_mask = variant == PipelineVariant::alpha_only ? 8u : target_mask & shader_mask &
        (target.format == TiledPixelFormat::rg16_float ? 3u : 15u);
    if (!write_mask) throw reject("unsupported_compiled_color_mask");
    const auto vertices = views.checked_vertices();
    const auto descriptors = resource_range(views.vertex_descriptor_address(), 32, snapshots);
    const auto& attributes = compiled.vertex.vertex_attributes;
    if (attributes.size() != 2 || attributes[0].location == attributes[1].location)
        throw reject("unsupported_metal_compiled_vertex_layout");
    for (const auto& attr : attributes) {
        if (attr.location > 1 || attr.components != 4 || attr.format_components != 4 ||
            attr.fetch_index || attr.guest_descriptor.size() != 4 ||
            std::memcmp(descriptors.data() + attr.location * 16, attr.guest_descriptor.data(), 16) != 0)
            throw reject("compiled_vertex_layout_mismatch");
    }

    const auto format = metal::metal_tiled_format(target.format);
    // Byte-identical linked libraries can have distinct input modules.
    // Keep composition pipelines scoped to the exact terminal fragment.
    auto* program = cache && stable_library ? &cache->program_for(stable_library) : nullptr;
    bool zero = false;
    const bool precise = program && specialize && cache->inline_stages;
    std::string module, vertex;
    if (composition) {
        module = digest(compiled.fragment.spirv).UTF8String;
    } else if (program && specialize && (precise || cache->zero_modulation)) {
        if (program->identity.empty()) program->identity = digest(*stable_library).UTF8String;
        // One library can correspond to multiple SPIR-V modules. Cache a
        // digest only alongside an exact immutable copy of its input.
        if (program->last_fragment != compiled.fragment.spirv || program->fragment_id.empty()) {
            cache->program_bytes -= program->last_fragment.size() * sizeof(Word);
            program->last_fragment = compiled.fragment.spirv;
            cache->program_bytes += program->last_fragment.size() * sizeof(Word);
            program->fragment_id = digest(program->last_fragment).UTF8String;
        }
        module = program->fragment_id;
        // The audited vertex passes normalized color unchanged to location 0.
        // The single nearest RGBA8 sample is finite. The specialized fragment
        // keeps the chroma key and replaces only the proven zero products.
        if (cache->zero_modulation && nearest_linear && write_mask == 15 &&
            format == MTLPixelFormatRGBA8Unorm && draw.require(0xa1e0) == 0x61010104 &&
            program->identity == "6ba17e2dce84ab6123cc5f10d05a4e44b88b4bcfae8151628a84ab8cdbe33c8c" &&
            module == "163f8e4f2f39c687c0f3369705965bc5bf939c4c1a98811dce79421eb8d13a7e" &&
            realtime_detail::zero_modulation(vertices, draw.count, views)) {
            vertex = digest(compiled.vertex.spirv).UTF8String;
            zero = vertex == "76f7a78fdd57501ee259882291ad754add8a75d2b6e838077cfdbe252e78b924";
        }
    }
    const ReplayCache::PipelineKey key{format, vertices.stride, write_mask, draw.require(0xa1e0), variant,
        zero ? "zero:" + module : precise ? "inline:" + module : composition ? module : ""};
    id<MTLLibrary> library = nil;
    if (program) {
        const auto found = program->pipelines.find(key);
        if (found != program->pipelines.end()) {
            cache->count(found->second.shader);
            return {found->second.state, vertices, raster};
        }
        library = program->library;
        lib = *stable_library;
    }
    NSError* error = nil;
    if (!library) {
        auto library_bytes = program ? realtime_detail::retained_library_data(stable_library) :
            dispatch_data_create(lib.data(), lib.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        library = [device newLibraryWithData:library_bytes error:&error];
        if (program) program->library = library;
    }
    if (!library) throw reject("compiled_metal_library_failed");
    auto vertex_descriptor = [MTLVertexDescriptor vertexDescriptor];
    for (const auto& attr : attributes) {
        auto attribute = vertex_descriptor.attributes[attr.location];
        attribute.format = attr.location ? MTLVertexFormatUChar4Normalized : MTLVertexFormatFloat4;
        attribute.offset = attr.location * 16;
        attribute.bufferIndex = 3;
    }
    vertex_descriptor.layouts[3].stride = vertices.stride;
    vertex_descriptor.layouts[3].stepFunction = MTLVertexStepFunctionPerVertex;

    auto descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexDescriptor = vertex_descriptor;
    // Fixed-function variants share entry points on the same immutable
    // library. Replacement fragment libraries have distinct identities.
    descriptor.vertexFunction = program && program->vertex ? program->vertex :
        native_metal::resolve(device, library, @"vertex_main", MTLFunctionTypeVertex);
    if (program) program->vertex = descriptor.vertexFunction;
    auto selected = ReplayCache::Shader::original;
    id<MTLLibrary> fragment_library = library;
    if (composition || precise || zero) {
        const char* directory = std::getenv(zero ? "PS5_RT_ZERO_LIBRARY" :
                                           precise ? "PS5_RT_SHADER_LIBRARY" : "PS5_RT_COMPOSITION_LIBRARY");
        if (!directory || !*directory) throw reject("missing_composition_directory");
        const std::string linked = composition ? digest(lib).UTF8String : program->identity;
        const auto stem = zero ? linked + "-" + vertex + "-" + module : linked + "-" + module;
        const auto path = std::filesystem::path(directory) /
            (stem + (zero ? ".rt16-zero" : precise ? ".rt16-inline" : ".rt16"));
        if (std::filesystem::exists(path)) {
            const auto file = read(path.c_str());
            const std::string prefix = zero ? "RT16zero1 " + linked + " " + vertex + " " + module + " " :
                (precise ? "RT16inline1 " : "RT16v1 ") + linked + " " + module + " ";
            const auto offset = prefix.size() + 65;
            if (file.size() <= offset) throw reject("invalid_composition_artifact");
            const auto data = std::span(file).subspan(offset);
            const auto header = prefix + digest(data).UTF8String + "\n";
            if (std::memcmp(file.data(), header.data(), offset))
                throw reject("composition_identity_mismatch");
            auto bytes = dispatch_data_create(data.data(), data.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            fragment_library = [device newLibraryWithData:bytes error:&error];
            if (!fragment_library) throw reject("composition_library_failed");
            selected = zero ? ReplayCache::Shader::zero :
                precise ? ReplayCache::Shader::inlined : ReplayCache::Shader::terminal;
        }
    }
    const bool original = program && selected == ReplayCache::Shader::original;
    descriptor.fragmentFunction = original && program->fragment ? program->fragment :
        native_metal::resolve(device, fragment_library, @"fragment_main", MTLFunctionTypeFragment);
    if (original) program->fragment = descriptor.fragmentFunction;
    if (!descriptor.vertexFunction || !descriptor.fragmentFunction)
        throw reject("compiled_metal_entry_missing");
    descriptor.rasterSampleCount = 1;
    auto color = descriptor.colorAttachments[0];
    color.pixelFormat = format;
    configure_blend(color, *raster.blend_equations);
    color.writeMask = (write_mask & 1 ? MTLColorWriteMaskRed : MTLColorWriteMaskNone) |
                      (write_mask & 2 ? MTLColorWriteMaskGreen : MTLColorWriteMaskNone) |
                      (write_mask & 4 ? MTLColorWriteMaskBlue : MTLColorWriteMaskNone) |
                      (write_mask & 8 ? MTLColorWriteMaskAlpha : MTLColorWriteMaskNone);
    if (variant == PipelineVariant::mask_coverage) configure_mask_coverage(color);
    auto pipeline = native_metal::pipeline(device, descriptor, program ? &cache->archive : nullptr, &error);
    if (!pipeline) throw reject("compiled_metal_pipeline_failed");
    if (program) {
        program->pipelines.emplace(key, ReplayCache::Pipeline{pipeline, selected});
        cache->count(selected);
        ++cache->pipeline_count;
    }
    return {pipeline, vertices, raster};
}

size_t active_fragment_user_words(const CommandEvent& draw) {
    const auto count_register = draw.require(0x2c0b);
    return ((count_register >> 1) & 31) | ((count_register >> 22) & 32);
}

template<size_t N>
bool live_descriptor(const CommandEvent& draw, const std::array<Word,N>& descriptor) {
    const size_t users = active_fragment_user_words(draw);
    if (users > 32) return false;
    for (size_t i = 0; i + N <= users; i += 4) {
        bool equal = true;
        for (size_t j = 0; j < N; ++j)
            equal &= draw.get(0x2c0c + i + j) == descriptor[j];
        if (equal) return true;
    }
    return false;
}

template<size_t N>
bool captured_descriptor(const CommandEvent& draw, const std::array<Word,N>& descriptor,
                         std::span<const Snapshot> snapshots, const metal::ReplayWrites* writes) {
    if (live_descriptor(draw, descriptor)) return true;
    // The observed indirect layout uses the final live user-data pair as
    // its SRT pointer. Borrow only the separately captured, rooted table.
    // No matching bytes outside this table can qualify an indirect bind.
    const size_t users = active_fragment_user_words(draw);
    if (users != 30 || !writes) return false;
    constexpr Word srt_register = 0x2c0c + 28;
    const Address pointer = draw.require(srt_register) | (Address(draw.require(srt_register + 1)) << 32);
    const auto root = std::ranges::find(snapshots, pointer, &Snapshot::address);
    if (!pointer || pointer % 16 || root == snapshots.end() ||
        root->data.size() < N * sizeof(Word) || root->data.size() > 128) return false;
    writes->require_unchanged(pointer, root->data.size(), draw.offset);
    for (size_t byte = 0; byte + sizeof(descriptor) <= root->data.size(); byte += 16)
        if (std::memcmp(root->data.data() + byte, descriptor.data(), sizeof(descriptor)) == 0)
            return true;
    return false;
}

struct CompiledSamples {
    metal::SampledSurfaces images;
    CompiledSampler sampler;
    std::array<Address, metal::ordered_image_slots> linear;
};

struct LinearImageBacking {
    std::array<Word, 8> descriptor;
    Address address;
    Word width, height, row_bytes;
    std::size_t size;
    std::vector<uint8_t> bytes;
    std::span<const uint8_t> borrowed;
    std::span<const uint8_t> payload() const {
        return borrowed.empty() ? std::span<const uint8_t>(bytes) : borrowed;
    }
};

using LinearImages = std::map<Address, LinearImageBacking>;
inline constexpr size_t max_linear_image_bytes = 32u * 1024 * 1024;

LinearImageBacking linear_image_layout(std::array<Word, 8> image, size_t offset) {
    // Pinned AnyPS5 selects slice 0 of a 2D array for an Image2D binding.
    // This profile covers the identity-mapped, single-level RGBA8 atlas.
    if ((image[1] & ~0xc00000ffu) != (56u << 20) || (image[2] & ~0x0fffcfffu) ||
        image[3] != 0xd0000facu || image[4] || image[5] != 0x700000u || image[6] || image[7])
        throw Error{"unsupported_linear_sampled_image", offset, 0, 0, "resource"};
    const Address address = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
    const Word width = 1 + (image[1] >> 30) + ((image[2] & 4095) << 2);
    const Word height = 1 + (image[2] >> 14);
    const Word row_bytes = (width * 4 + 255) & ~Word{255};
    const size_t bytes = size_t(row_bytes) * height;
    if (!address || bytes > max_linear_image_bytes)
        throw Error{"invalid_linear_sampled_extent", offset, address, bytes, "resource"};
    check_resource_range(address, bytes);
    return {image, address, width, height, row_bytes, bytes, {}, {}};
}

CompiledSamples compiled_samples(const CompiledModule& fragment, const CommandEvent& draw,
                                 std::span<const Snapshot> snapshots = {},
                                 const metal::ReplayWrites* writes = nullptr,
                                 const LinearImages* linear_images = nullptr,
                                 ReplayCache* cache = nullptr,
                                 const ReplayCache::LibraryBytes& library = {}) {
    const auto& images = binding(fragment, CompiledBindingKind::sampled_image, CompiledBindingRole::guest_images, 68, draw.offset);
    const auto& samplers = binding(fragment, CompiledBindingKind::sampler, CompiledBindingRole::guest_samplers, 122, draw.offset);
    metal::SampledSurfaces result{};
    std::array<Address, metal::ordered_image_slots> linear{};
    std::array<Word,4> sampling{};
    if (!images.count || images.count > result.size() || images.image_shape != 1 || samplers.count != 1 ||
        images.guest_descriptor.size() != images.count * 8 || samplers.guest_descriptor.size() != sampling.size() ||
        (!images.image_samplers.empty() && (images.image_samplers.size() != images.count ||
         !std::ranges::all_of(images.image_samplers, [](uint64_t mask) { return mask == 1; }))))
        throw Error{"unsupported_metal_compiled_image_layout", draw.offset, 0, 0, "renderer"};
    std::ranges::copy(samplers.guest_descriptor, sampling.begin());
    if (!captured_descriptor(draw, sampling, snapshots, writes))
        throw Error{"compiled_sampler_metadata_mismatch", draw.offset, 0, 0, "renderer"};
    const auto sampler = decode_compiled_sampler(sampling, draw.offset);
    bool null_sampling_verified = false;
    for (size_t i = 0; i < images.count; ++i) {
        std::array<Word,8> image{};
        std::copy_n(images.guest_descriptor.begin() + i * image.size(), image.size(), image.begin());
        if (!captured_descriptor(draw, image, snapshots, writes))
            throw Error{"compiled_image_metadata_mismatch", draw.offset, 0, 0, "renderer"};
        if (null_compiled_image(image)) {
            if (!null_sampling_verified) {
                const auto verified = cache ? cache->verify_null_sampling(library, fragment.spirv)
                                            : supports_compiled_null_sampling(fragment.spirv);
                if (!verified)
                    throw Error{"unsupported_compiled_null_image_operation", draw.offset, 0, 0, "renderer"};
                null_sampling_verified = true;
            }
        } else if (image[3] == 0xd0000facu && linear_images) {
            const auto image_layout = linear_image_layout(image, draw.offset);
            const auto found = linear_images->find(image_layout.address);
            if (found == linear_images->end())
                throw Error{"missing_linear_sampled_backing", draw.offset, image_layout.address, image_layout.size, "resource"};
            if (found->second.descriptor != image)
                throw Error{"linear_sampled_descriptor_mismatch", draw.offset, image_layout.address, image_layout.size, "resource"};
            linear[i] = image_layout.address;
        } else {
            result[i] = tiled_image_geometry(image, TiledFormatPolicy::compiled);
        }
    }
    return {result, sampler, linear};
}

struct StorageProof {
    Word offset, array_element, bytes;
    NSString* fragment_reflection_hash;
    NSString* fragment_spirv_hash;
};

StageResources ordered_fragment_resources(const CompiledModule& fragment, const CommandEvent& draw,
                                          std::span<const Snapshot> snapshots, const FillBatch& fills,
                                          const metal::ReplayWrites& writes, const StorageProof* proof) {
    StageResources result{};
    const auto data = std::ranges::find(fragment.bindings, CompiledBindingRole::shader_data, &CompiledBinding::role);
    const bool materialized = data != fragment.bindings.end();
    if (fragment.push_offset || fragment.push_constants.size() > 128 ||
        (materialized && !fragment.push_constants.empty()))
        throw Error{"unsupported_metal_compiled_push_layout", draw.offset, 0, 0, "renderer"};
    if (materialized) {
        const size_t users = fragment.shader_data_user_words.size();
        if (fragment.bindings.size() != 4 || data->kind != CompiledBindingKind::storage_buffer ||
            data->descriptor_set || data->binding != 127 || data->count != 1 ||
            fragment.runtime_image_count || users > 32 || fragment.memory_offset_dword != users ||
            fragment.shader_data_dwords != users + 1 || data->guest_descriptor.size() != users + 1 ||
            data->guest_descriptor.back() != 0)
            throw Error{"unsupported_compiled_shader_data_layout", draw.offset, 0, 0, "renderer"};
        Word registers = 0;
        for (size_t i = 0; i < users; ++i) {
            const auto reg = fragment.shader_data_user_words[i];
            if (reg >= 32 || (registers & (Word{1} << reg)) ||
                draw.get(0x2c0c + reg).value_or(0) != data->guest_descriptor[i])
                throw Error{"compiled_shader_data_register_mismatch", draw.offset, 0, 0, "renderer"};
            registers |= Word{1} << reg;
        }
        result.shader_data = data->guest_descriptor;
        result.storage_base = 0;
    } else {
        std::ranges::copy(fragment.push_constants, result.push.begin());
        if (fragment.bindings.size() == 2) return result;
        if (fragment.bindings.size() != 3 || fragment.push_constants.empty())
            throw Error{"unsupported_metal_compiled_binding_layout", draw.offset, 0, 0, "renderer"};
    }

    const auto& storage = binding(fragment, CompiledBindingKind::storage_buffer, CompiledBindingRole::guest_buffers, 65, draw.offset);
    const size_t count = storage.count;
    const auto checked_reads = [count](const std::vector<bool>& flags) {
        return flags.size() == count && std::ranges::none_of(flags, std::identity{});
    };
    if (!count || count > (materialized ? 1 : 2) || storage.guest_descriptor.size() != count * 4 ||
        storage.buffer_extent.size() != count || storage.buffer_read_bound.size() != count ||
        !checked_reads(storage.buffer_written) || !checked_reads(storage.buffer_atomic))
        throw Error{"unsupported_metal_compiled_storage", draw.offset, 0, 0, "renderer"};
    result.buffer_count = count;
    for (size_t element = 0; element < count; ++element) {
        std::array<Word,4> descriptor{};
        std::copy_n(storage.guest_descriptor.begin() + element * 4, 4, descriptor.begin());
        if (descriptor[3]) throw Error{"unsupported_compiled_storage_descriptor", draw.offset, 0, 0, "renderer"};
        descriptor[3] = 0x4dfac;
        if (!captured_descriptor(draw, descriptor, snapshots, &writes))
            throw Error{"compiled_storage_descriptor_mismatch", draw.offset, 0, 0, "renderer"};
        const Float4Buffer guest(descriptor, descriptor[2]);
        size_t size = storage.buffer_extent[element];
        if (!storage.buffer_read_bound[element]) {
            if (!proof || proof->offset != draw.offset || proof->array_element != element)
                throw Error{"unbounded_compiled_storage_read", draw.offset, guest.address(), 0, "resource"};
            size = proof->bytes;
        } else if (storage.buffer_read_bound[element] != size) {
            throw Error{"unsupported_compiled_storage_extent", draw.offset, guest.address(), size, "resource"};
        }
        if (!size || size % 4 || size > Address(guest.records()) * 16)
            throw Error{"unsupported_compiled_storage_extent", draw.offset, guest.address(), size, "resource"};
        for (size_t slot = 0; slot < fills.destinations(); ++slot)
            if (fill_overlaps(fills.extent(slot), guest.address(), size))
                throw Error{"compiled_storage_fill_alias", draw.offset, guest.address(), size, "resource"};
        writes.require_unchanged(guest.address(), size, draw.offset);
        result.sizes[result.storage_base + element] = static_cast<Word>(size);
        try {
            result.buffers[element] = resource_range(guest.address(), size, snapshots);
        } catch (Error& error) {
            error.offset = draw.offset;
            if (std::string_view(error.reason) == "missing_range") error.reason = "missing_compiled_storage_range";
            throw;
        }
    }
    return result;
}

// The caller has checked the full extent and uniform packed pixel with
// check_clear(). Only UNorm endpoints are independent of rounding.
std::optional<MTLClearColor> immediate_flip_clear(const metal::OrderedFrameReplay& plan, size_t i,
                                                  TiledSurface surface, const FillBatch::StepInfo& step) {
    if (!plan.complete || i >= plan.draws.size() || step.prior_draws != i ||
        surface != plan.flip_target || surface.format != TiledPixelFormat::rgba8_unorm)
        return {};
    const auto& next = plan.draws[i];
    const auto& before = next.versions.before;
    if (next.target != surface || before.writer != SurfaceWriter::clear ||
        before.address != surface.address || before.offset != step.offset ||
        std::ranges::any_of(next.sampled, [&](const auto& sample) {
            return sample && fill_overlaps(step.extent, sample->address, sample->size);
        }))
        return {};
    std::array<double, 4> rgba{};
    for (unsigned c = 0; c < rgba.size(); ++c) {
        const auto channel = (step.expected[0] >> (8 * c)) & 255u;
        if (channel == 255) rgba[c] = 1.0; else if (channel != 0) return {};
    }
    return MTLClearColorMake(rgba[0], rgba[1], rgba[2], rgba[3]);
}

id<MTLRenderCommandEncoder> begin_compiled_render(id<MTLCommandBuffer> commands, id<MTLTexture> target,
                                                 id<MTLBuffer> visibility, size_t offset, id<MTLTexture> second = nil) {
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (second) {
        pass.colorAttachments[1].texture = second;
        pass.colorAttachments[1].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[1].storeAction = MTLStoreActionStore;
    }
    pass.visibilityResultBuffer = visibility;
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) throw Error{"compiled_metal_render_encoder", offset, 0, 0, "renderer"};
    return encoder;
}

void encode_draw(id<MTLDevice> device, id<MTLCommandBuffer> commands, const CommandEvent& draw,
                 const PreparedPipeline& prepared, const StageResources& vertex_resources,
                 const StageResources& fragment_resources, id<MTLTexture> target_texture,
                 std::span<const id<MTLTexture>> sampled_textures, CompiledSampler sampling,
                 id<MTLBuffer> visibility = nil, ReplayCache* cache = nullptr,
                 id<MTLRenderCommandEncoder> open_pass = nil,
                 id<MTLBuffer> light_args = nil, id<MTLRenderPipelineState> alpha_only = nil,
                 id<MTLRenderPipelineState> coverage = nil) {
    const auto reject = [&](const char* reason) {
        return Error{reason, draw.offset, 0, 0, "renderer"};
    };
    const auto& [pipeline, vertices, raster] = prepared;
    auto sampler = cache ? cache->sampler(sampling) : metal::compiled_sampler(device, sampling);
    const size_t vertex_prefix = size_t(raster.first_vertex) * vertices.stride;
    if (vertex_prefix > 16u * 1024 * 1024 || vertices.bytes.size() > 16u * 1024 * 1024 - vertex_prefix)
        throw reject("compiled_vertex_upload_budget");
    auto* uploads = open_pass && cache ? &cache->uploads : nullptr;
    const auto [vertex_data, vertex_offset] = uploads ?
        uploads->copy(device, vertices.bytes, vertex_prefix) :
        DrawUploads::standalone(device, vertices.bytes, vertex_prefix);
    if (!sampler || !vertex_data) throw reject("compiled_metal_draw_resources");
    auto encoder = open_pass ? open_pass : begin_compiled_render(commands, target_texture, visibility, draw.offset);
    [encoder setRenderPipelineState:pipeline];
    [encoder setVertexBuffer:vertex_data offset:vertex_offset atIndex:3];
    bind_stage(device, encoder, vertex_resources, true, draw.offset, uploads);
    bind_stage(device, encoder, fragment_resources, false, draw.offset, uploads);
    for (NSUInteger slot = 0; slot < sampled_textures.size(); ++slot)
        [encoder setFragmentTexture:sampled_textures[slot] atIndex:slot];
    [encoder setFragmentSamplerState:sampler atIndex:0];
    [encoder setViewport:MTLViewport{raster.x,raster.y,raster.width,raster.height,0,1}];
    [encoder setScissorRect:MTLScissorRect{raster.left,raster.top,raster.scissor_width,raster.scissor_height}];
    if (visibility) [encoder setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
    const auto topology = raster.topology == PrimitiveTopology::line_list ? MTLPrimitiveTypeLine : MTLPrimitiveTypeTriangle;
    if (coverage) {
        [encoder setRenderPipelineState:coverage];
        [encoder drawPrimitives:topology vertexStart:raster.first_vertex vertexCount:raster.vertex_count];
        [encoder setRenderPipelineState:pipeline];
    }
    if (light_args) {
        [encoder drawPrimitives:topology indirectBuffer:light_args indirectBufferOffset:0];
        [encoder setRenderPipelineState:alpha_only];
        [encoder drawPrimitives:topology indirectBuffer:light_args
            indirectBufferOffset:sizeof(MTLDrawPrimitivesIndirectArguments)];
    } else {
        [encoder drawPrimitives:topology vertexStart:raster.first_vertex vertexCount:raster.vertex_count];
    }
    if (!open_pass) [encoder endEncoding];
}

}

static CompiledDraw read_compiled_draw_with_proof(NSString* hash,
                                                  const char* const paths[4], const StorageProof* proof) {
    @autoreleasepool {
        auto vertex = stage(hash, CompiledStage::vertex, paths[0], paths[1]);
        auto fragment = stage(hash, CompiledStage::fragment, paths[2], paths[3],
                              proof ? proof->fragment_reflection_hash : nil,
                              proof ? std::optional{proof->array_element} : std::nullopt);
        if (proof && ![digest(fragment.module.spirv) isEqual:proof->fragment_spirv_hash])
            fail("compiled_storage_proof_identity_mismatch");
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

CompiledDraw read_compiled_draw(std::span<const uint8_t> capture, const char* const paths[4]) {
    return read_compiled_draw_with_proof(digest(capture), paths, nullptr);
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
        const auto lib = load_translation(compiled, metal_paths);
        if (!compiled.vertex.specialization.empty() || !compiled.fragment.specialization.empty())
            throw reject("unsupported_metal_compiled_specialization");

        std::vector<Snapshot> snapshots;
        for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
        const PrimitiveViews views(draw, snapshots, FramePolicy::generic);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::cerr << "reason=metal_unavailable stage=renderer packet_word_offset=" << draw.offset << '\n';
            return 77;
        }

        const auto prepared = prepare_pipeline(device, compiled, draw, bound.reset_state, target, views,
                                               snapshots, lib);
        const auto& raster = prepared.raster;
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

        const auto sampling = compiled_samples(compiled.fragment, draw);
        const auto& samples = sampling.images;
        if (!samples[0] || std::ranges::any_of(std::span(samples).subspan(1), [](const auto& sample) { return sample.has_value(); }))
            throw reject("unsupported_first_draw_sampled_layout");
        const auto sampled = *samples[0];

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
        const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
                                                          capture.commands.address, FramePolicy::generic);
        metal::ReplayWrites writes;
        for (const auto& event : frame.events) {
            if (const auto* sync = std::get_if<SyncEvent>(&event); sync && sync->offset < draw.offset)
                writes.observe(*sync);
        }
        writes.require_immutable_inputs(capture.commands.address, capture.commands.words.size() * sizeof(Word),
                                        snapshots, draw.offset);
        writes.require_unchanged(target.address, target.size, draw.offset, target_fill.offset);
        writes.require_unchanged(sampled.address, sampled.size, draw.offset, sampled_fill.offset);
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
                const auto pitch = surface.row_bytes();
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

        auto visibility = [device newBufferWithLength:sizeof(uint64_t) options:MTLResourceStorageModeShared];
        if (!visibility) throw reject("compiled_metal_visibility_allocation");
        *static_cast<uint64_t*>(visibility.contents) = 0;
        encode_draw(device, commands, draw, prepared, vertex_resources, fragment_resources,
                    target_texture, std::span{&sampled_texture, 1}, sampling.sampler, visibility);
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

namespace {
using metal::OrderedFrameReplay;
using metal::ReplayRegistration;
using metal::SampledSurfaces;

NSDictionary* json_bytes(std::span<const uint8_t> bytes) {
    return object([NSJSONSerialization JSONObjectWithData:
        [NSData dataWithBytes:bytes.data() length:bytes.size()] options:0 error:nil]);
}

NSDictionary* json_file(const char* path) {
    return json_bytes(read(path));
}

struct OrderedArtifact {
    CompiledDraw draw;
    std::vector<uint8_t> library;
    CompiledSampler sampler{};
    std::optional<StorageProof> storage_proof;
    std::array<Address, metal::ordered_image_slots> linear{};
    ReplayCache::LibraryBytes stable_library;
    std::shared_ptr<const CompiledDraw> shared_draw{};
    const CompiledDraw& modules() const { return shared_draw ? *shared_draw : draw; }
};

struct RegistrationReceipt {
    Word flip_offset, attachment_offset;
    bool after_suspend{};
};

RegistrationReceipt read_registration_receipt(NSDictionary* record, const SubmissionCapture& capture,
                                              const ReplayRegistration& registration) {
    if (word(record[@"queue"]) != capture.queue_id || word(record[@"sequence"]) != capture.sequence ||
        integer(record[@"submit_pc"], UINT64_MAX) != capture.submit_pc ||
        integer(record[@"dcb_address"], UINT64_MAX) != capture.commands.address ||
        word(record[@"dcb_words"]) != capture.commands.words.size())
        fail("ordered_registration_receipt_submission_mismatch");
    const auto slots = array(record[@"slot_addresses"], 2);
    if (slots.count != 2 || registration.slot >= slots.count)
        fail("ordered_registration_receipt_slot_mismatch");
    constexpr Address max_address = (Address{1} << 48) - 1;
    const std::array<Address, 2> addresses{integer(slots[0], max_address), integer(slots[1], max_address)};
    if (!addresses[0] || !addresses[1] || addresses[0] == addresses[1] ||
        addresses[registration.slot] != registration.address)
        fail("ordered_registration_receipt_slot_mismatch");
    const auto first = rgba_tiles(addresses[0], registration.width, registration.height);
    const auto second = rgba_tiles(addresses[1], registration.width, registration.height);
    const auto [low, high] = std::minmax(first.address, second.address);
    if (high - low < first.size) fail("ordered_registration_receipt_slot_overlap");
    bool after_suspend = false;
    if (record[@"queue_initial_state"] || record[@"suspend_after_sequence"]) {
        if (![@"after_suspend" isEqual:record[@"queue_initial_state"]] ||
            capture.origin != Origin::live || capture.queue_id != 1 || capture.sequence <= 1 ||
            word(record[@"suspend_after_sequence"]) != capture.sequence - 1)
            fail("ordered_registration_suspend_mismatch");
        after_suspend = true;
    }
    return {word(record[@"flip_packet_word_offset"]), word(record[@"attachment_draw_word_offset"]),
            after_suspend};
}

std::string artifact_path(const std::filesystem::path& root, id value) {
    if (![value isKindOfClass:NSString.class] || ![value length])
        fail("invalid_ordered_artifact_path");
    NSString* path = value;
    const auto raw = path.UTF8String;
    if (!raw || [path lengthOfBytesUsingEncoding:NSUTF8StringEncoding] != std::strlen(raw))
        fail("invalid_ordered_artifact_path");
    const std::filesystem::path relative(raw);
    if (relative.is_absolute() || std::ranges::find(relative, "..") != relative.end())
        fail("invalid_ordered_artifact_path");
    return (root / relative).string();
}

struct InitialAttachments {
    std::vector<TiledSurface> surfaces;
    std::vector<std::vector<uint8_t>> storage;
    std::vector<OrderedReplayAttachment> views;

    void read(NSArray* records, const std::filesystem::path& root) {
        size_t remaining = 8u * 1024 * 1024;
        for (id value in array(records, 8)) {
            const auto row = object(value);
            const auto surface = color_tiles(integer(row[@"address"], (Address{1} << 48) - 1),
                word(row[@"width"]), word(row[@"height"]),
                static_cast<TiledPixelFormat>(integer(row[@"format"], 2)));
            if (surface.size > remaining || integer(row[@"bytes"], remaining) != surface.size)
                fail("invalid_initial_attachment_extent");
            const auto path = root / ("initial-attachment-" + std::to_string(views.size()) + ".tiled");
            if (![[NSString stringWithUTF8String:path.filename().c_str()] isEqual:row[@"file"]] ||
                !std::filesystem::is_regular_file(std::filesystem::symlink_status(path)))
                fail("invalid_initial_attachment_path");
            auto& bytes = storage.emplace_back(surface.size);
            std::ifstream file(path, std::ios::binary);
            if (!file.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) ||
                file.peek() != std::char_traits<char>::eof() || ![digest(bytes) isEqual:row[@"sha256"]])
                fail("initial_attachment_hash_mismatch");
            remaining -= surface.size;
            surfaces.push_back(surface);
            views.push_back({surface, bytes});
        }
    }
};

LinearImages read_linear_images(NSArray* records, const std::filesystem::path& root) {
    LinearImages result;
    size_t remaining = max_linear_image_bytes;
    for (id value in array(records, 8)) {
        const auto row = object(value);
        const auto descriptor = words(row[@"descriptor"]);
        std::array<Word, 8> image{};
        if (descriptor.size() != image.size()) fail("invalid_linear_sampled_descriptor");
        std::ranges::copy(descriptor, image.begin());
        auto backing = linear_image_layout(image, 0);
        if (integer(row[@"address"], (Address{1} << 48) - 1) != backing.address ||
            integer(row[@"bytes"], max_linear_image_bytes) != backing.size || backing.size > remaining)
            fail("linear_sampled_backing_extent_mismatch");
        const std::filesystem::path path = artifact_path(root, row[@"file"]);
        if (path.parent_path() != root || !std::filesystem::is_regular_file(std::filesystem::symlink_status(path)))
            fail("invalid_linear_sampled_backing_path");
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file || file.tellg() != static_cast<std::streamoff>(backing.size))
            fail("linear_sampled_backing_extent_mismatch");
        backing.bytes.resize(backing.size);
        if (!file.seekg(0).read(reinterpret_cast<char*>(backing.bytes.data()), backing.bytes.size()) ||
            file.peek() != std::char_traits<char>::eof() || ![digest(backing.bytes) isEqual:row[@"sha256"]])
            fail("linear_sampled_backing_hash_mismatch");
        remaining -= backing.size;
        if (!result.try_emplace(backing.address, std::move(backing)).second)
            fail("duplicate_linear_sampled_backing");
    }
    return result;
}

void validate_linear_images(const OrderedFrameReplay& plan, const LinearImages& images,
                            const std::set<Address>& sampled, const SubmissionCapture& capture) {
    for (const auto& [address, image] : images) {
        if (!sampled.contains(address)) fail("unused_linear_sampled_backing");
        const auto overlaps = [&](Address base, size_t size) {
            return size && (address <= base ? base - address < image.size : address - base < size);
        };
        for (const auto* buffer : {&capture.commands, &capture.vertex, &capture.fragment})
            if (overlaps(buffer->address, buffer->words.size() * sizeof(Word)))
                throw Error{"linear_sampled_backing_alias", 0, address, image.size, "resource"};
        for (const auto& resource : capture.resources)
            if (overlaps(resource.address, resource.bytes.size()))
                throw Error{"linear_sampled_backing_alias", 0, address, image.size, "resource"};
        for (const auto& [tiled_address, surface] : plan.textures)
            if (overlaps(tiled_address, surface.size))
                throw Error{"linear_sampled_backing_alias", 0, address, image.size, "resource"};
        for (const auto& [other_address, other] : images)
            if (address != other_address && overlaps(other_address, other.size))
                throw Error{"linear_sampled_backing_alias", 0, address, image.size, "resource"};
        for (size_t i = 0; i < plan.fills.dispatches(); ++i) {
            const auto fill = plan.fills.step(i);
            if (overlaps(fill.extent.address, fill.extent.size))
                throw Error{"linear_sampled_backing_alias", fill.offset, address, image.size, "resource"};
        }
        plan.writes.require_unchanged(address, image.size, capture.commands.words.size());
    }
}

StorageProof load_storage_proof(const char* path, const SubmissionCapture& capture,
                                std::span<const uint8_t> capture_bytes, const char* manifest_path,
                                NSDictionary* manifest, NSString* manifest_hash) {
    const auto proof = json_file(path);
    if (word(proof[@"version"]) != 1 || ![digest(capture_bytes) isEqual:proof[@"capture_sha256"]] ||
        ![manifest_hash isEqual:proof[@"manifest_sha256"]] ||
        ![@"fragment" isEqual:proof[@"stage"]] || word(proof[@"set"]) != 0 || word(proof[@"binding"]) != 65 ||
        !boolean(proof[@"requires_exact_host_buffer_size"]) || word(proof[@"length_member"]) != 0)
        fail("compiled_storage_proof_identity_mismatch");
    const auto identity = object(proof[@"draw"]);
    const StorageProof result{word(identity[@"packet_word_offset"]), word(proof[@"array_element"]),
                              word(proof[@"range_bytes"]), proof[@"reflection_sha256"],
                              proof[@"spirv_sha256"]};
    if (!result.fragment_reflection_hash || !result.fragment_spirv_hash)
        fail("compiled_storage_proof_identity_mismatch");
    if (!result.bytes || word(proof[@"stride_bytes"]) != 16 || result.bytes % 16 ||
        word(proof[@"dword_count"]) != result.bytes / sizeof(Word))
        fail("invalid_compiled_storage_proof_extent");
    NSDictionary* entry = nil;
    for (id row in array(manifest[@"draws"], 128))
        if (word(object(row)[@"packet_word_offset"]) == result.offset) {
            if (entry) fail("compiled_storage_proof_identity_mismatch");
            entry = object(row);
        }
    if (!entry) fail("compiled_storage_proof_missing_draw");
    const auto diagnostics = array(entry[@"missing_or_unsupported_inputs"]);
    if (![@"blocked_inputs" isEqual:entry[@"status"]] || diagnostics.count != 1)
        fail("compiled_storage_proof_diagnostic_mismatch");
    const auto diagnostic = object(diagnostics[0]);
    if (![@"fragment_static_buffer" isEqual:diagnostic[@"stage"]] ||
        ![@"unbounded_buffer_read" isEqual:diagnostic[@"reason"]] || word(diagnostic[@"bytes"]) != 0)
        fail("compiled_storage_proof_diagnostic_mismatch");
    const auto root = std::filesystem::path(manifest_path).parent_path();
    const auto vertex = object(entry[@"vertex"]), fragment = object(entry[@"fragment"]);
    const auto vs = artifact_path(root, vertex[@"module"]), vm = artifact_path(root, vertex[@"reflection"]);
    const auto fs = artifact_path(root, fragment[@"module"]), fm = artifact_path(root, fragment[@"reflection"]);
    const char* stage_paths[]{vs.c_str(), vm.c_str(), fs.c_str(), fm.c_str()};
    const auto pair = read_compiled_draw_with_proof(digest(capture_bytes), stage_paths, &result);
    if (pair.queue != word(identity[@"queue"]) || pair.sequence != word(identity[@"sequence"]) ||
        pair.packet_word_offset != result.offset || pair.first_vertex != word(identity[@"first_vertex"]) ||
        pair.vertex_count != word(identity[@"vertex_count"]) ||
        ![digest(pair.fragment.spirv) isEqual:proof[@"spirv_sha256"]])
        fail("compiled_storage_proof_identity_mismatch");

    const auto& ssbo = binding(pair.fragment, CompiledBindingKind::storage_buffer,
                               CompiledBindingRole::guest_buffers, 65, result.offset);
    if (result.array_element >= ssbo.count || ssbo.count > 2 || ssbo.guest_descriptor.size() != ssbo.count * 4 ||
        ssbo.buffer_extent.size() != ssbo.count || ssbo.buffer_read_bound.size() != ssbo.count ||
        ssbo.buffer_read_bound[result.array_element] || ssbo.buffer_extent[result.array_element] > result.bytes ||
        ssbo.buffer_written != std::vector<bool>(ssbo.count, false) ||
        ssbo.buffer_atomic != std::vector<bool>(ssbo.count, false))
        fail("compiled_storage_proof_binding_mismatch");
    const auto* descriptor = ssbo.guest_descriptor.data() + 4 * result.array_element;
    const Address base = descriptor[0] | (Address(descriptor[1] & 0xffff) << 32);
    if (descriptor[1] >> 16 != 16 || Address(descriptor[2]) * 16 != result.bytes || descriptor[3])
        fail("compiled_storage_proof_extent_mismatch");
    if (integer(diagnostic[@"guest_address"], (Address{1} << 48) - 1) != base)
        fail("compiled_storage_proof_diagnostic_mismatch");
    const auto guards = guarded_storage_load_count(pair.fragment.spirv, 0, 65, result.array_element, 0);
    if (!guards || guards != word(proof[@"guarded_loads"])) fail("compiled_storage_proof_guard_mismatch");

    std::vector<Snapshot> snapshots;
    for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
    const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
                                                       capture.commands.address, FramePolicy::generic);
    for (const auto& event : frame.events) {
        const auto* packet = std::get_if<CommandEvent>(&event);
        if (!packet || packet->offset != result.offset) continue;
        validate_compiled_draw(pair, capture, *packet);
        const std::array<Word,4> guest{descriptor[0],descriptor[1],descriptor[2],0x4dfac};
        if (!live_descriptor(*packet, guest)) fail("compiled_storage_proof_descriptor_mismatch");
        (void)resource_range(base, result.bytes, snapshots);
        return result;
    }
    fail("compiled_storage_proof_missing_draw");
}

void validate_pack_stage(const CompiledModule& module, NSDictionary* stage) {
    const bool vertex = module.stage == CompiledStage::vertex;
    NSString* entry = vertex ? @"vertex_main" : @"fragment_main";
    const auto remap = object(stage[@"binding_remap"]);
    if (![entry isEqual:remap[@"entry_point"]] || array(remap[@"resources"], 16).count != module.bindings.size())
        fail("unsupported_ordered_pack_stage_abi");
    size_t buffers = 0;
    const bool has_shader_data = std::ranges::any_of(module.bindings, [](const auto& entry) {
        return entry.role == CompiledBindingRole::shader_data;
    });
    const Word storage_base = has_shader_data ? 0 : 1;
    std::set<std::pair<Word, Word>> slots;
    for (id item in array(remap[@"resources"], 16)) {
        const auto resource = object(item);
        const auto set = word(resource[@"set"]), binding = word(resource[@"binding"]);
        const auto found = std::ranges::find_if(module.bindings, [&](const auto& expected) {
            return set == expected.descriptor_set && binding == expected.binding;
        });
        if (set || found == module.bindings.end() || !slots.emplace(set, binding).second ||
            word(resource[@"count"]) != found->count)
            fail("ordered_pack_binding_identity_mismatch");

        const Word index = word(resource[@"metal_index"]);
        NSString* space = resource[@"metal_namespace"];
        NSString* type = resource[@"type"];
        if (found->kind == CompiledBindingKind::storage_buffer && found->role == CompiledBindingRole::guest_buffers &&
            found->count > 0 && found->count <= (has_shader_data ? 1u : 2u) && !buffers &&
            [@"buffer" isEqual:space] && [@"storage_buffer" isEqual:type] && index == storage_base &&
            boolean(resource[@"needs_byte_size"])) {
            buffers = found->count;
        } else if (!vertex && found->role == CompiledBindingRole::shader_data && found->kind == CompiledBindingKind::storage_buffer &&
                   found->binding == 127 && found->count == 1 && index == 1 &&
                   [@"buffer" isEqual:space] && [@"storage_buffer" isEqual:type] && !boolean(resource[@"needs_byte_size"])) {
            // Materialized shader data occupies the former push buffer's separate binding.
        } else if (!vertex && found->kind == CompiledBindingKind::sampled_image &&
                   found->role == CompiledBindingRole::guest_images && found->count > 0 && found->count <= metal::ordered_image_slots &&
                   [@"texture" isEqual:space] && [@"sampled_image" isEqual:type] && index == 0 &&
                   [@"float" isEqual:resource[@"sample_scalar"]] && [@"2d" isEqual:resource[@"shape"]]) {
            // The compiled shader binds the complete 2D float texture array.
        } else if (!vertex && found->kind == CompiledBindingKind::sampler &&
                   found->role == CompiledBindingRole::guest_samplers && found->count == 1 &&
                   [@"sampler" isEqual:space] && [@"sampler" isEqual:type] && index == 0) {
            // A single runtime sampler serves the proved image/sampler pairs.
        } else {
            fail("unsupported_ordered_pack_resource_abi");
        }
        const auto indices = array(resource[@"element_indices"], metal::ordered_image_slots);
        if (indices.count != found->count) fail("unsupported_ordered_pack_resource_abi");
        for (size_t i = 0; i < indices.count; ++i)
            if (word(indices[i]) != index + i) fail("unsupported_ordered_pack_resource_abi");
    }

    id push = remap[@"push_constant"];
    id size_table = remap[@"buffer_size_table"];
    if (push == NSNull.null) {
        if (vertex || (buffers && !has_shader_data)) fail("unsupported_ordered_pack_push_abi");
    } else {
        const auto push_desc = object(push);
        if (has_shader_data || module.push_offset || word(push_desc[@"metal_index"]) ||
            word(push_desc[@"declared_bytes"]) != 128 || word(push_desc[@"required_payload_bytes"]) > module.push_constants.size())
            fail("unsupported_ordered_pack_push_abi");
    }
    if (!buffers) {
        if (size_table != NSNull.null) fail("unsupported_ordered_pack_size_abi");
        return;
    }
    const auto table = object(size_table);
    if (word(table[@"metal_index"]) != 25 || word(table[@"minimum_bytes"]) > 3 * sizeof(Word))
        fail("unsupported_ordered_pack_size_abi");
    const auto indices = array(table[@"uint_indices"], 2);
    if (indices.count != buffers) fail("unsupported_ordered_pack_size_abi");
    for (size_t i = 0; i < indices.count; ++i)
        if (word(indices[i]) != i + storage_base) fail("unsupported_ordered_pack_size_abi");
}

// Optional evidence for range sharing. An old/minimal pack without the
// supporting files is still usable for its exact draw.
std::optional<Word> triangle_basis(const std::filesystem::path& root, NSDictionary* row,
                                   NSDictionary* translation, const CompiledDraw& draw) {
    try {
        const auto rule = object(row[@"barycentric_lowering"]);
        const bool phased = rule[@"basis_offset"] != nil;
        if (rule.count != (phased ? 7 : 6) || ![rule isEqual:translation[@"barycentric_lowering"]] ||
            ![@"perspective_triangle_list_basis" isEqual:rule[@"kind"]] ||
            ![@"center_perspective" isEqual:rule[@"interpolation"]] ||
            word(rule[@"vertex_start"]) != draw.first_vertex || word(rule[@"vertex_count"]) != draw.vertex_count ||
            !draw.vertex_count || draw.vertex_count % 3 || uint64_t(draw.first_vertex) + draw.vertex_count > INT32_MAX)
            return {};
        const Word offset = phased ? word(rule[@"basis_offset"]) : draw.first_vertex;
        if (phased && offset != draw.first_vertex % 3) return {};
        const auto location = word(rule[@"location"]);
        if (location >= 32 || word(rule[@"source_fragment_location"]) >= 32 ||
            location == word(rule[@"source_fragment_location"])) return {};
        for (NSString* stage in @[@"vertex", @"fragment"]) {
            const bool vertex = [stage isEqual:@"vertex"];
            const auto packed = object(row[stage]), variant = object(translation[stage]);
            id spv = variant[@"translated_spirv_path"];
            if (![spv isEqual:packed[@"translated_spirv_path"]] ||
                ![variant[@"translated_spirv_sha256"] isEqual:packed[@"translated_spirv_sha256"]] ||
                ![digest(read(artifact_path(root, spv).c_str())) isEqual:variant[@"translated_spirv_sha256"]])
                return {};
            auto ports = array(object(packed[@"binding_remap"])[vertex ? @"outputs" : @"inputs"]);
            unsigned matches = 0;
            for (id value in ports) {
                auto port = object(value);
                if (word(port[@"location"]) != location) continue;
                NSString* name = vertex ? @"ps5_perspective_barycentric" : @"gl_BaryCoordKHR";
                if (![name isEqual:port[@"name"]] || ![@"float" isEqual:port[@"scalar"]] ||
                    word(port[@"components"]) != 3 || word(port[@"width"]) != 32 ||
                    ![@"center_perspective" isEqual:port[@"metal_interpolation"]]) return {};
                for (NSString* flag in @[@"flat", @"centroid", @"sample", @"per_vertex", @"no_perspective"])
                    if (![@NO isEqual:port[flag]]) return {};
                ++matches;
            }
            if (matches != 1) return {};
            if (!vertex) continue;
            const auto bytes = read(artifact_path(root, packed[@"msl_path"]).c_str());
            if (![digest(bytes) isEqual:packed[@"msl_sha256"]]) return {};
            std::string_view code(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            // Only the pinned, single-return lowering is recognized. Other
            // vertex-ID consumers or compiler spellings stay exact-only.
            constexpr std::string_view parameter = "uint gl_VertexIndex [[vertex_id]]";
            const auto declaration = code.find(parameter);
            const std::string expression = " = (uint(int(gl_VertexIndex)) - " + std::to_string(offset) + "u) % 3u;";
            const auto use = code.find(expression);
            if (declaration == code.npos || use == code.npos || declaration >= use ||
                code.find("gl_VertexIndex") != declaration + 5 ||
                code.find("gl_VertexIndex", declaration + parameter.size()) != use + expression.find("gl_VertexIndex") ||
                code.find("gl_VertexIndex", use + expression.size()) != code.npos) return {};
            const auto binding = code.rfind("uint _", use);
            if (binding == code.npos || binding + 6 >= use) return {};
            const std::string id(code.substr(binding + 5, use - binding - 5));
            if (id.find_first_not_of("0123456789", 1) != id.npos) return {};
            const auto output = "out.ps5_perspective_barycentric = float3(float(" + id +
                " == 0u), float(" + id + " == 1u), float(" + id + " == 2u));";
            if (code.find(output, use) == code.npos) return {};
        }
        return offset;
    } catch (const Error&) {
        return {};
    }
}

std::vector<uint8_t> load_pack_library(const std::filesystem::path& root, NSDictionary* pack,
                                      NSDictionary* packed_row, NSDictionary* export_row,
                                      const std::filesystem::path& export_root, const CompiledDraw& draw,
                                      const StorageProof* proof, bool* range_independent = nullptr,
                                      std::optional<Word>* basis = nullptr) {
    if (word(packed_row[@"ordinal"]) != word(export_row[@"ordinal"]) ||
        word(packed_row[@"packet_word_offset"]) != draw.packet_word_offset ||
        word(packed_row[@"first_vertex"]) != draw.first_vertex || word(packed_row[@"vertex_count"]) != draw.vertex_count ||
        ![export_row[@"pair_id"] isEqual:packed_row[@"pair_id"]])
        fail("ordered_pack_draw_identity_mismatch");
    if (![@"translated" isEqual:packed_row[@"status"]])
        throw Error{"ordered_pack_translation_unavailable", draw.packet_word_offset, 0, 0, "packet"};

    const auto metadata = artifact_path(root, packed_row[@"metal_translation_manifest"]);
    const auto metadata_bytes = read(metadata.c_str());
    if (![digest(metadata_bytes) isEqual:packed_row[@"metal_translation_manifest_sha256"]])
        fail("ordered_pack_translation_manifest_mismatch");
    const auto translation = object([NSJSONSerialization JSONObjectWithData:
        [NSData dataWithBytes:metadata_bytes.data() length:metadata_bytes.size()] options:0 error:nil]);
    if (word(translation[@"version"]) != 1 || ![@"translated" isEqual:translation[@"status"]] ||
        ![pack[@"capture_sha256"] isEqual:translation[@"capture_sha256"]] ||
        ![pack[@"source_frame_sha256"] isEqual:translation[@"source_frame_sha256"]] ||
        ![pack[@"toolchain_sha256"] isEqual:translation[@"toolchain_sha256"]] ||
        ![packed_row[@"pair_id"] isEqual:translation[@"pair_id"]])
        fail("ordered_pack_translation_manifest_mismatch");

    bool reusable = !proof && !packed_row[@"barycentric_lowering"] && !translation[@"barycentric_lowering"];
    const auto verify = [&](NSString* name, const CompiledModule& module) {
        const auto exported = object(export_row[name]), packed = object(packed_row[name]);
        const auto variant = object(translation[name]);
        // Barycentric lowering bakes the starting vertex into the rewritten SPIR-V.
        // Fail closed on either stage, including an unknown future rewrite.
        if (variant[@"translated_spirv_path"] || variant[@"translated_spirv_sha256"] ||
            packed[@"translated_spirv_path"] || packed[@"translated_spirv_sha256"])
            reusable = false;
        const auto reflection = artifact_path(export_root, exported[@"reflection"]);
        if (![digest(module.spirv) isEqual:variant[@"module_sha256"]] ||
            ![exported[@"request_sha256"] isEqual:variant[@"request_sha256"]] ||
            ![variant[@"binding_remap"] isEqual:packed[@"binding_remap"]] ||
            ![digest(read(reflection.c_str())) isEqual:packed[@"reflection_sha256"]])
            fail("ordered_pack_stage_identity_mismatch");
        if (proof && module.stage == CompiledStage::fragment) {
            if (![proof->fragment_reflection_hash isEqual:packed[@"reflection_sha256"]] ||
                ![proof->fragment_spirv_hash isEqual:variant[@"module_sha256"]])
                fail("compiled_storage_proof_identity_mismatch");
            if (variant[@"translated_spirv_path"] || variant[@"translated_spirv_sha256"] ||
                packed[@"translated_spirv_path"] || packed[@"translated_spirv_sha256"])
                fail("compiled_storage_proof_translated_module_unsupported");
        }
        validate_pack_stage(module, variant);
    };
    verify(@"vertex", draw.vertex);
    verify(@"fragment", draw.fragment);
    const auto path = artifact_path(root, translation[@"artifact_path"]);
    auto bytes = read(path.c_str());
    if (![digest(bytes) isEqual:translation[@"artifact_sha256"]]) fail("ordered_pack_library_hash_mismatch");
    if (basis && !proof && packed_row[@"barycentric_lowering"])
        *basis = triangle_basis(root, packed_row, translation, draw);
    if (range_independent) *range_independent = reusable;
    return bytes;
}

std::vector<OrderedReplayLabel> resolve_completion_labels(const OrderedFrameReplay& plan, const SubmissionCapture& capture) {
    std::vector<OrderedReplayLabel> labels;
    for (const auto& event : plan.memory_writes) {
        Address value = event.value;
        std::size_t count = event.bytes;
        if (event.kind == SyncOp::standalone_release) {
            const auto select = event.mask >> 29;
            if (((event.mask >> 24) & 7) || select > 2)
                throw Error{"unsupported_completion_release_payload", event.offset, event.address, 0, "packet"};
            if (!select || !event.address) continue;
            count = select == 1 ? 4 : 8;
            value = event.standalone_value;
        } else {
            const auto command_bytes = capture.commands.words.size() * sizeof(Word);
            if (count != 4 || command_bytes < count || event.address < capture.commands.address ||
                event.address - capture.commands.address > command_bytes - count)
                throw Error{"completion_label_outside_dcb_scratch", event.offset, event.address, count, "packet"};
        }
        if (!count || count > sizeof(value) || !event.address || event.address % count)
            throw Error{"unsupported_completion_label", event.offset, event.address, count, "packet"};
        check_resource_range(event.address, count);
        const auto overlaps = [&](const FillBatch::StepInfo& step) {
            return fill_overlaps(step.extent, event.address, count);
        };
        for (std::size_t i = 0; i < plan.fills.dispatches(); ++i)
            if (overlaps(plan.fills.step(i)))
                throw Error{"completion_label_resource_alias", event.offset, event.address, count, "packet"};
        labels.push_back({event.address, event.offset, count, value});
    }
    return labels;
}

void completion_file(const std::filesystem::path& path, std::span<const uint8_t> bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    out.close();
    if (!out) fail("ordered_completion_export_write_failed");
}

void export_completion(const char* directory_name, const OrderedFrameReplay& plan,
                       const SubmissionCapture& capture, std::span<const OrderedReplayLabel> labels,
                       NSString* capture_hash, NSString* manifest_hash, NSString* receipt_hash,
                       const std::map<Address, id<MTLTexture>>& textures,
                       const FillEncoder& encoder, std::span<const OrderedReplayAttachment> initial) {
    std::filesystem::path directory{directory_name};
    std::error_code error;
    if (!std::filesystem::create_directory(directory, error))
        fail("ordered_completion_directory_must_be_new");
    auto resources = [NSMutableArray<NSDictionary*> array];
    const auto emit = [&](Address address, std::span<const uint8_t> payload) {
        const auto& state = plan.final_writers.at(address);
        std::vector<uint8_t> tiled;
        auto entry = [NSMutableDictionary dictionary];
        entry[@"layout"] = @"raw";
        const auto it = plan.textures.find(address);
        if (it != plan.textures.end()) {
            const auto& surface = it->second;
            if (surface.size != payload.size()) fail("ordered_completion_extent_mismatch");
            if (state.writer == SurfaceWriter::draw) {
                std::vector<uint8_t> packed(std::size_t(surface.row_bytes()) * surface.height);
                [textures.at(address) getBytes:packed.data() bytesPerRow:surface.row_bytes()
                     fromRegion:MTLRegionMake2D(0,0,surface.width,surface.height) mipmapLevel:0];
                tiled.assign(payload.begin(), payload.end());
                write_guest_surface(surface, packed, tiled);
                payload = tiled;
            }
            entry[@"layout"] = @"sw_64kb_r_x";
            entry[@"width"] = @(surface.width);
            entry[@"height"] = @(surface.height);
            entry[@"pixel_bytes"] = @(surface.pixel_bytes());
            switch (surface.format) {
            case TiledPixelFormat::rgba8_unorm: entry[@"format"] = @"rgba8_unorm"; break;
            case TiledPixelFormat::rgb10a2_unorm: entry[@"format"] = @"rgb10a2_unorm"; break;
            case TiledPixelFormat::rg16_float: entry[@"format"] = @"rg16_float"; break;
            case TiledPixelFormat::rgba16_float: entry[@"format"] = @"rgba16_float"; break;
            case TiledPixelFormat::rgba32_float: entry[@"format"] = @"rgba32_float"; break;
            }
        }
        const auto name = "resource-" + std::to_string(resources.count) + ".bin";
        completion_file(directory / name, payload);
        entry[@"address"] = @(address);
        entry[@"bytes"] = @(payload.size());
        entry[@"version"] = @(state.version);
        entry[@"writer_packet_word_offset"] = @(state.offset);
        entry[@"writer"] = state.writer == SurfaceWriter::draw ? @"draw" : @"fill";
        entry[@"file"] = [NSString stringWithUTF8String:name.c_str()];
        entry[@"sha256"] = digest(payload);
        [resources addObject:entry];
    };
    for (std::size_t slot = 0; slot < encoder.destinations().size(); ++slot) {
        const auto& output = encoder.destinations()[slot];
        const auto extent = plan.fills.extent(slot);
        if (output.address != extent.address || output.buffer.length != extent.size)
            fail("ordered_completion_extent_mismatch");
        const auto* contents = static_cast<const uint8_t*>(output.buffer.contents);
        if (!contents) fail("ordered_completion_inaccessible_buffer");
        emit(extent.address, {contents, extent.size});
    }
    for (const auto& backing : initial) {
        const auto address = backing.surface.address;
        if (plan.final_writers.contains(address) && std::ranges::none_of(encoder.destinations(),
                [&](const auto& item) { return item.address == address; }))
            emit(address, backing.bytes);
    }
    auto writes = [NSMutableArray<NSDictionary*> array];
    for (const auto& label : labels) {
        auto bytes = [NSMutableArray<NSNumber*> arrayWithCapacity:label.bytes];
        for (std::size_t i = 0; i < label.bytes; ++i)
            [bytes addObject:@((label.value >> (i * 8)) & 0xff)];
        [writes addObject:@{@"address":@(label.address), @"packet_word_offset":@(label.offset),
                           @"bytes":bytes}];
    }
    const auto document = @{
        @"version":@1, @"status":@"gpu_completed", @"origin":@"live",
        @"capture_sha256":capture_hash, @"manifest_sha256":manifest_hash,
        @"registration_sha256":receipt_hash,
        @"queue":@(capture.queue_id), @"sequence":@(capture.sequence), @"submit_pc":@(capture.submit_pc),
        @"dcb_address":@(capture.commands.address), @"dcb_words":@(capture.commands.words.size()),
        @"flip":@{@"handle":@(plan.flip.handle), @"slot":@(plan.flip.buffer), @"packet_word_offset":@(plan.flip.offset),
                  @"attachment_writer_packet_word_offset":@(plan.flip_writer.offset), @"address":@(plan.flip_target.address),
                  @"width":@(plan.flip_target.width), @"height":@(plan.flip_target.height),
                  @"row_bytes":@(plan.flip_target.row_bytes())},
        @"presented":@NO, @"resources":resources, @"labels":writes,
    };
    NSError* json_error = nil;
    NSData* bytes = [NSJSONSerialization dataWithJSONObject:document options:NSJSONWritingSortedKeys error:&json_error];
    if (!bytes) fail("ordered_completion_manifest_encode_failed");
    completion_file(directory / "completion.json.tmp", {static_cast<const uint8_t*>(bytes.bytes), bytes.length});
    std::filesystem::rename(directory / "completion.json.tmp", directory / "completion.json", error);
    if (error) fail("ordered_completion_manifest_publish_failed");
}

struct OrderedReadback {
    std::map<Address, size_t> offsets;
    id<MTLBuffer> buffer;

    OrderedReadback() = default;
    OrderedReadback(ReplayCache& cache, const OrderedFrameReplay& plan, id<MTLCommandBuffer> commands) {
        size_t bytes = 0;
        for (const auto& [address, surface] : plan.textures) {
            const auto writer = plan.final_writers.find(address);
            if (writer == plan.final_writers.end() || writer->second.writer != SurfaceWriter::draw) continue;
            if (surface.row_bytes() % 256)
                throw Error{"unsupported_ordered_readback_pitch", 0, address, 0, "renderer"};
            offsets.emplace(address, bytes);
            bytes += size_t(surface.row_bytes()) * surface.height;
        }
        // The consumer may still hold an earlier completion. Never modify
        // its published bytes, even if replay is invoked again before release.
        if (cache.completion_bytes.use_count() != 1)
            cache.completion_bytes = std::make_shared<CompletionBytes>();
        auto& lease = cache.completion_bytes->packed;
        {
            lease.reset();
            for (auto& item : cache.display_pool) {
                if (!item) item = std::make_shared<PackedBuffer>();
                if (item.use_count() == 1) { lease = item; break; }
            }
            if (!lease) lease = std::make_shared<PackedBuffer>();
        }
        auto& packed = lease->metal;
        if (!packed || packed.length < bytes)
            packed = [cache.device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        buffer = packed;
        auto blit = [commands blitCommandEncoder];
        if (!buffer || !blit) throw Error{"compiled_metal_readback_allocation", 0, 0, 0, "renderer"};
        for (const auto& [address, offset] : offsets) {
            const auto& surface = plan.textures.at(address);
            const size_t pitch = surface.row_bytes();
            [blit copyFromTexture:cache.textures.at(address) sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(surface.width, surface.height, 1)
                         toBuffer:buffer destinationOffset:offset destinationBytesPerRow:pitch
          destinationBytesPerImage:pitch * surface.height];
        }
        [blit endEncoding];
    }

    std::span<const uint8_t> pixels(TiledSurface surface) const {
        const auto* base = static_cast<const uint8_t*>(buffer.contents);
        return {base + offsets.at(surface.address), size_t(surface.row_bytes()) * surface.height};
    }
};

// Both intervals use Metal's host timebase. Count overlapping execution once
// and exclude any gap between completion of the prefix and start of the tail.
constexpr double gpu_busy_seconds(double a, double b, double c, double d) {
    return (b - a) + (d - c) - std::max(0.0, std::min(b, d) - std::max(a, c));
}
static_assert(gpu_busy_seconds(1, 2, 4, 6) == 3);
static_assert(gpu_busy_seconds(1, 4, 3, 6) == 5);
static_assert(gpu_busy_seconds(1, 6, 2, 3) == 5);

int run_ordered_compiled(const OrderedFrameReplay& plan, const SubmissionCapture& capture,
                         std::span<const OrderedArtifact> artifacts, std::vector<uint8_t>* rgba,
                         const char* completion_dir, NSString* capture_hash, NSString* manifest_hash,
                         NSString* receipt_hash, bool after_suspend, const LinearImages& linear_images,
                         std::span<const OrderedReplayAttachment> initial_attachments = {},
                         ReplayCache* retained = nullptr, OrderedReplayCompletion* completion = nullptr, bool async_gpu = false, bool display = false,
                         const FragmentObserver* observer = nullptr) {
    const auto reject = [](const char* reason, size_t offset = 0) {
        return Error{reason, offset, 0, 0, "renderer"};
    };
    const auto encode_start = ReplayClock::now();
    std::optional<ReplayCache> ephemeral;
    if (!retained) retained = &ephemeral.emplace();
    auto& cache = *retained;
    auto device = cache.device;
    if (!device) return 77;
    std::vector<Snapshot> snapshots;
    for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
    struct PreparedDraw {
        PreparedPipeline graphics;
        StageResources vertex, fragment;
        id<MTLRenderPipelineState> alpha_only, coverage;
    };
    std::vector<PreparedDraw> prepared;
    prepared.reserve(plan.draws.size());
    const auto prepare_draws = [&] {
        for (size_t i = 0; i < plan.draws.size(); ++i) {
            const auto& draw = plan.draws[i].packet;
            const auto& compiled = artifacts[i].modules();
            if (compiled.vertex.physical_addresses || compiled.fragment.physical_addresses ||
                compiled.vertex.physical_address_abi || compiled.fragment.physical_address_abi)
                throw reject("unsupported_metal_physical_address_abi", draw.offset);
            if (compiled.vertex.runtime_abi != 14 || compiled.fragment.runtime_abi != 14)
                throw reject("unsupported_metal_compiled_runtime_abi", draw.offset);
            if (!compiled.vertex.specialization.empty() || !compiled.fragment.specialization.empty())
                throw reject("unsupported_metal_compiled_specialization", draw.offset);
            if (compiled.vertex.bindings.size() != 1)
                throw reject("unsupported_metal_compiled_binding_layout", draw.offset);
            const PrimitiveViews views(draw, snapshots, FramePolicy::generic);
            const auto vertex = stage_resources(compiled.vertex,
                binding(compiled.vertex, CompiledBindingKind::storage_buffer, CompiledBindingRole::guest_buffers, 0, draw.offset),
                snapshots, plan.fills, {views.viewport_buffer(), views.dimensions_buffer()}, draw.offset, &plan.writes);
            const auto& proof = artifacts[i].storage_proof;
            const auto fragment = ordered_fragment_resources(compiled.fragment, draw, snapshots, plan.fills, plan.writes,
                                                             proof ? &*proof : nullptr);
            auto pipeline = prepare_pipeline(device, compiled, draw, plan.reset_state, plan.draws[i].target,
                                             views, snapshots, artifacts[i].library, after_suspend, &cache, artifacts[i].stable_library,
                                             PipelineVariant::normal,
                                             completion && !ephemeral && cache.composition && i + 1 == plan.draws.size(),
                                             completion && !ephemeral && i + 1 < plan.draws.size(),
                                             artifacts[i].linear[0] && !plan.draws[i].sampled[0] &&
                                             artifacts[i].sampler == CompiledSampler::nearest_clamp);
            plan.writes.require_unchanged(views.vertex_descriptor_address(), 32, draw.offset);
            plan.writes.require_unchanged(views.selectors_address(), 8, draw.offset);
            plan.writes.require_unchanged(pipeline.vertices.address, pipeline.vertices.bytes.size(), draw.offset);
            id<MTLRenderPipelineState> alpha_only = nil;
            const auto& target = plan.draws[i].target;
            // Lighting and mask coverage affect pixels even without a realtime completion sink.
            if (target.format == TiledPixelFormat::rgba8_unorm &&
                target.width == 320 && target.height == 180 &&
                is_light_pass(draw.require(0xa08e) & draw.require(0xa08f), draw.require(0xa1e0),
                              compiled.vertex_count, compiled.fragment.guest_entry, snapshots,
                              [](std::span<const uint8_t> code) { return std::string(digest(code).UTF8String); })) {
                alpha_only = prepare_pipeline(device, compiled, draw, plan.reset_state, target,
                    views, snapshots, artifacts[i].library, after_suspend, &cache,
                    artifacts[i].stable_library, PipelineVariant::alpha_only).pipeline;
            }
            id<MTLRenderPipelineState> coverage = nil;
            if (i && draw.require(0xa08e) == 14) {
                const auto pass = [&](size_t index) {
                    const auto& item = plan.draws[index];
                    const auto& packet = item.packet;
                    return LightMaskPass{item.target, item.versions.before, item.versions.after,
                        packet.require(0xa08e), packet.require(0xa08f), packet.require(0xa1e0),
                        packet.count, artifacts[index].modules().fragment.guest_entry};
                };
                const auto tiles = pass(i - 1);
                if (needs_mask_coverage(tiles, pass(i), snapshots,
                        [](std::span<const uint8_t> code) { return std::string(digest(code).UTF8String); })) {
                    for (size_t j = 0; j < plan.fills.dispatches(); ++j) {
                        const auto step = plan.fills.step(j);
                        if (step.offset != tiles.before.offset || step.expected != decltype(step.expected){}) continue;
                        coverage = prepare_pipeline(device, compiled, draw, plan.reset_state, target,
                            views, snapshots, artifacts[i].library, after_suspend, &cache,
                            artifacts[i].stable_library, PipelineVariant::mask_coverage).pipeline;
                        break;
                    }
                }
            }
            prepared.push_back({std::move(pipeline), vertex, fragment, alpha_only, coverage});
        }
    };
    const bool split = async_gpu && completion && !plan.draws.empty() &&
                       !plan.groups.empty() && plan.groups.front().prior_draws == 0;
    if (!split) prepare_draws();

    std::vector<OrderedReplayLabel> labels;
    if (completion_dir || completion) {
        labels = resolve_completion_labels(plan, capture);
        for (const auto& input : initial_attachments) {
            const auto writer = plan.final_writers.find(input.surface.address);
            if (writer != plan.final_writers.end())
                plan.writes.require_unchanged(input.surface.address, input.surface.size,
                                              capture.commands.words.size(), writer->second.offset);
        }
        for (std::size_t i = 0; i < plan.fills.destinations(); ++i) {
            const auto extent = plan.fills.extent(i);
            plan.writes.require_unchanged(extent.address, extent.size, capture.commands.words.size(),
                                          plan.final_writers.at(extent.address).offset);
        }
    }
    auto& textures = cache.textures;
    std::erase_if(textures, [&](const auto& item) {
        // A VideoOut flip commonly alternates between two allocations.
        // Retain one previous flip (bounded to 64 MiB) alongside this plan.
        return !(item.first == cache.previous_flip && item.second.allocatedSize <= 64u * 1024 * 1024) &&
            !plan.textures.contains(item.first) && !linear_images.contains(item.first);
    });
    size_t remaining = 128u * 1024 * 1024;
    for (const auto& [address, surface] : plan.textures) {
        const size_t size = size_t(surface.row_bytes()) * surface.height;
        if (size > remaining) throw reject("ordered_texture_budget");
        remaining -= size;
        auto texture = cache.texture(address, metal::metal_tiled_format(surface.format),
                                     surface.width, surface.height,
                                     MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget,
                                     completion ? MTLStorageModePrivate : MTLStorageModeShared);
        if (!texture) throw reject("compiled_metal_texture_allocation");
    }
    if (!cache.sampled_bytes.empty()) {
        std::erase_if(cache.sampled_bytes, [&](const auto& item) {
            return !linear_images.contains(item.first);
        });
    }
    size_t snapshot_budget = completion && cache.optimized ? max_linear_image_bytes : 0;
    for (const auto& [address, image] : linear_images) {
        if (image.size > remaining) throw reject("ordered_texture_budget");
        remaining -= image.size;
        auto texture = cache.texture(address, MTLPixelFormatRGBA8Unorm, image.width, image.height,
                                     MTLTextureUsageShaderRead);
        if (!texture) throw reject("compiled_metal_texture_allocation");
        const auto bytes = image.payload();
        const bool retain = image.size <= snapshot_budget && bytes.size() == image.size;
        if (retain) {
            snapshot_budget -= image.size;
            auto prior = cache.sampled_bytes.find(address);
            if (prior != cache.sampled_bytes.end() && prior->second.size() == bytes.size() &&
                std::memcmp(prior->second.data(), bytes.data(), bytes.size()) == 0)
                continue;
        }
        cache.sampled_bytes.erase(address);
        [texture replaceRegion:MTLRegionMake2D(0, 0, image.width, image.height) mipmapLevel:0
                     withBytes:bytes.data() bytesPerRow:image.row_bytes];
        if (retain) cache.sampled_bytes.try_emplace(address, bytes.begin(), bytes.end());
    }
    if (!cache.zero_texture) throw reject("compiled_metal_texture_allocation");
    auto commands = [cache.queue commandBuffer];
    if (!commands) throw reject("compiled_metal_command_buffer_failed");
    if (!initial_attachments.empty()) {
        auto blit = [commands blitCommandEncoder];
        if (!blit) throw reject("compiled_metal_blit_failed");
        // One buffer per retained worker, reused only after synchronous retirement.
        // The initial attachment planner has already bounded the aggregate to 8 MiB.
        const bool reuse = retained && completion && cache.optimized;
        if (reuse && !cache.initial_upload)
            cache.initial_upload = [device newBufferWithLength:8u * 1024 * 1024 options:MTLResourceStorageModeShared];
        size_t next_offset = 0;
        for (const auto& backing : initial_attachments) {
            const auto& surface = backing.surface;
            const auto pitch = surface.row_bytes();
            const size_t size = size_t(pitch) * surface.height;
            if (pitch % 256) throw reject("unsupported_initial_attachment_pitch");
            auto staging = reuse ? cache.initial_upload :
                [device newBufferWithLength:size options:MTLResourceStorageModeShared];
            if (!staging || next_offset > staging.length || size > staging.length - next_offset)
                throw reject("compiled_initial_attachment_allocation_failed");
            auto* linear = static_cast<uint8_t*>(staging.contents) + next_offset;
            if (reuse) {
                realtime_detail::unpack_attachment(surface, backing.bytes, {linear, size});
            } else {
                const auto pixel = surface.pixel_bytes();
                for (Word y = 0; y < surface.height; ++y)
                    for (Word x = 0; x < surface.width; ++x)
                        std::memcpy(linear + size_t(y) * pitch + size_t(x) * pixel,
                                    backing.bytes.data() + guest_surface_offset(surface, x, y), pixel);
            }
            const auto offset = next_offset;
            if (reuse) next_offset += size;
            [blit copyFromBuffer:staging sourceOffset:offset sourceBytesPerRow:pitch
                  sourceBytesPerImage:size sourceSize:MTLSizeMake(surface.width, surface.height, 1)
                  toTexture:textures.at(surface.address) destinationSlice:0 destinationLevel:0
                  destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
        [blit endEncoding];
    }
    FillEncoder encoder;
    auto* fills = &cache.fills;
    if (completion && cache.optimized && plan.fills.dispatches()) {
        if (cache.completion_bytes.use_count() != 1)
            cache.completion_bytes = std::make_shared<CompletionBytes>();
        auto& pool = cache.completion_bytes->leased_fills;
        if (!pool) pool = std::make_unique<FillRenderer>();
        fills = pool.get();
    }
    if (plan.fills.dispatches() && encoder.prepare(*fills, commands, plan.fills, completion != nullptr))
        throw reject("compiled_ordered_fill_failed");

    // Only the independent leading compute/blit pass may run ahead. Keep
    // cache-backed allocations leased even if later draw preparation throws.
    struct Prefix {
        id<MTLCommandBuffer> buffer = nil;
        ReplayClock::time_point commit{};
        ~Prefix() { if (buffer) [buffer waitUntilCompleted]; }
    } prefix;
    // The completion-only realtime path creates a fresh encoder at every
    // existing boundary. Reuse only the immutable pass settings within this
    // command buffer, changing the texture after the prior encoder ends.
    MTLRenderPassDescriptor* realtime_pass = nil;
    MTLRenderPassColorAttachmentDescriptor* realtime_color = nil;
    if (completion && cache.optimized) {
        realtime_pass = [MTLRenderPassDescriptor renderPassDescriptor];
        realtime_color = realtime_pass.colorAttachments[0];
        realtime_color.loadAction = MTLLoadActionLoad;
        realtime_color.storeAction = MTLStoreActionStore;
    }
    auto group = plan.groups.begin();
    id<MTLRenderCommandEncoder> open_pass = nil;
    Address open_target{};
    const auto close_pass = [&] {
        [open_pass endEncoding];
        open_pass = nil;
        open_target = 0;
    };
    for (size_t i = 0; i <= plan.draws.size(); ++i) {
        // A replacement clear cannot outlive this fill-to-draw boundary.
        std::optional<MTLClearColor> clear;
        if (group != plan.groups.end() && group->prior_draws == i) {
            close_pass();
            if (encoder.group(group->first, group->count, completion != nullptr))
                throw reject("compiled_ordered_fill_failed", plan.fills.step(group->first).offset);
            auto blit = [commands blitCommandEncoder];
            if (!blit) throw reject("compiled_metal_blit_failed");
            for (const auto& [address, index] : group->last_step) {
                const auto tex = textures.find(address);
                if (tex == textures.end()) continue;
                const auto step = plan.fills.step(index);
                const auto& surface = plan.textures.at(address);
                surface.check_clear(step.extent, step.expected);
                const auto pitch = surface.row_bytes();
                // The required buffer-to-texture source row alignment applies
                // even though the tile-invariant clear makes row ordering free.
                if (pitch % 256) throw reject("unsupported_ordered_clear_pitch", step.offset);
                auto source = encoder.destinations().at(step.slot).buffer;
                // Retain the actual compute output, including guest padding.
                // Replace only the initialization blit into the next attachment.
                if (completion && cache.optimized && surface == plan.flip_target &&
                    source.length == surface.size && tex->second.pixelFormat == MTLPixelFormatRGBA8Unorm) {
                    clear = immediate_flip_clear(plan, i, surface, step);
                    if (clear) continue;
                }
                [blit copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:pitch
                      sourceBytesPerImage:pitch * surface.height sourceSize:MTLSizeMake(surface.width,surface.height,1)
                      toTexture:tex->second destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
            }
            [blit endEncoding];
            ++group;
            if (split && i == 0) {
                auto tail = [cache.queue commandBuffer];
                if (!tail) throw reject("compiled_metal_command_buffer_failed");
                prefix.commit = ReplayClock::now();
                [commands commit];
                prefix.buffer = commands;
                if (!encoder.continue_on(tail)) throw reject("compiled_fill_continuation_failed");
                commands = tail;
                prepare_draws();
            }
        }
        if (i == plan.draws.size()) break;
        const auto& draw = plan.draws[i];
        const auto& ready = prepared[i];
        const auto& image = binding(artifacts[i].modules().fragment, CompiledBindingKind::sampled_image,
                                    CompiledBindingRole::guest_images, 68, draw.packet.offset);
        std::array<id<MTLTexture>, metal::ordered_image_slots> samples;
        for (size_t slot = 0; slot < image.count; ++slot) {
            const auto& sample = draw.sampled[slot];
            const auto address = sample ? sample->address : artifacts[i].linear[slot];
            samples[slot] = address ? textures.at(address) : cache.zero_texture;
        }
        const auto target = textures.at(draw.target.address);
        id<MTLBuffer> light_args = nil;
        if (ready.alpha_only && image.count == 1 && draw.sampled[0] &&
            samples[0].pixelFormat == MTLPixelFormatRGBA8Unorm &&
            samples[0].width == 320 && samples[0].height == 180) {
            close_pass();
            light_args = cache.light_mask.encode(device, commands, samples[0], ready.graphics.raster.first_vertex);
        }
        // Consecutive draws to the same attachment cannot sample it: the
        // ordered plan rejects attachment feedback before encoding.
        if (completion && (!open_pass || open_target != draw.target.address)) {
            close_pass();
            if (clear) {
                // A one-use descriptor keeps the cached load action untouched.
                auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
                auto color = pass.colorAttachments[0];
                color.texture = target;
                color.loadAction = MTLLoadActionClear;
                color.clearColor = *clear;
                color.storeAction = MTLStoreActionStore;
                open_pass = [commands renderCommandEncoderWithDescriptor:pass];
                if (!open_pass) throw reject("compiled_metal_render_encoder", draw.packet.offset);
            } else if (realtime_color) {
                realtime_color.texture = target;
                open_pass = [commands renderCommandEncoderWithDescriptor:realtime_pass];
                if (!open_pass) throw reject("compiled_metal_render_encoder", draw.packet.offset);
            } else {
                open_pass = begin_compiled_render(commands, target, nil, draw.packet.offset);
            }
            open_target = draw.target.address;
        }
        if (observer && ready.fragment.buffer_count >= 2)
            (*observer)(capture.sequence, i, draw.packet.offset, ready.fragment.buffers[1]);
        encode_draw(device, commands, draw.packet, ready.graphics, ready.vertex, ready.fragment,
                    target, std::span(samples).first(image.count), artifacts[i].sampler, nil, &cache, open_pass,
                    light_args, ready.alpha_only, ready.coverage);
    }
    close_pass();
    const auto readback = completion ? OrderedReadback(cache, plan, commands) : OrderedReadback{};
    // The packed image remains available as native RGBA. The independently
    // leased tiled buffer replaces the host swizzle only for full-width tiles.
    const auto& flip_target = plan.flip_target;
    id<MTLBuffer> tiled_flip = nil;
    if (completion && cache.optimized && flip_target.pixel_bytes() == 4 &&
        flip_target.width % 128 == 0 && flip_target.size >= 16u * 1024 * 1024 &&
        readback.offsets.contains(flip_target.address)) {
        for (const auto& dst : encoder.destinations()) {
            if (dst.address != flip_target.address) continue;
            auto& leased = cache.completion_bytes->tiled_flip;
            if (!leased || leased.length != flip_target.size)
                leased = [device newBufferWithLength:flip_target.size options:MTLResourceStorageModeShared];
            if (cache.tiler.encode(device, commands, flip_target, readback.buffer,
                                   readback.offsets.at(flip_target.address), dst.buffer, leased))
                tiled_flip = leased;
            break;
        }
    }
    const double encode_end = prefix.buffer ? NSProcessInfo.processInfo.systemUptime : 0;
    const auto wait_start = ReplayClock::now();
    [commands commit];
    [commands waitUntilCompleted];
    auto head = prefix.buffer;
    if (head) {
        [head waitUntilCompleted];
        prefix.buffer = nil;
        if (head.status != MTLCommandBufferStatusCompleted)
            throw reject("compiled_ordered_prefix_failed");
    }
    const auto readback_start = ReplayClock::now();
    if (completion) {
        completion->encode_us = std::chrono::duration_cast<std::chrono::microseconds>(wait_start - encode_start).count();
        completion->wait_us = std::chrono::duration_cast<std::chrono::microseconds>(readback_start - wait_start).count();
        completion->gpu_commit_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            (head ? prefix.commit : wait_start).time_since_epoch()).count();
        completion->terminal_draws = cache.terminal_draws;
        completion->inline_draws = cache.inline_draws;
        completion->zero_draws = cache.zero_draws;
        completion->gpu_complete_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            readback_start.time_since_epoch()).count();
        if (commands.GPUStartTime > 0 && commands.GPUEndTime >= commands.GPUStartTime)
            completion->gpu_us = uint64_t((commands.GPUEndTime - commands.GPUStartTime) * 1'000'000);
        if (head) {
            completion->split = true;
            completion->prefix_encode_us = std::chrono::duration_cast<std::chrono::microseconds>(
                wait_start - prefix.commit).count();
            if (head.GPUStartTime > 0 && head.GPUEndTime >= head.GPUStartTime && completion->gpu_us) {
                completion->gpu_overlap_us = std::min(completion->prefix_encode_us, uint64_t(
                    std::max(0.0, std::min(encode_end, head.GPUEndTime) - head.GPUStartTime) * 1'000'000));
                completion->gpu_us = uint64_t(gpu_busy_seconds(head.GPUStartTime, head.GPUEndTime,
                    commands.GPUStartTime, commands.GPUEndTime) * 1'000'000);
            } else completion->gpu_us = 0;
        }
    }
    if (commands.status != MTLCommandBufferStatusCompleted) {
        const auto offset = plan.complete ? plan.flip_writer.offset : plan.draws.back().packet.offset;
        throw reject("compiled_ordered_execution_failed", offset);
    }
    if (!plan.complete) return 0;
    const auto& output = plan.flip_target;
    cache.previous_flip = output.address;
    if (completion) {
        completion->rgba = readback.pixels(output);
        if (display) {
            completion->display_buffer = std::shared_ptr<const void>(
                cache.completion_bytes->packed, (__bridge const void*)readback.buffer);
            completion->display_offset = readback.offsets.at(output.address);
        }
        auto& payloads = cache.completion_bytes->resources;
        std::vector<const OrderedReplayAttachment*> drawn_without_fill;
        for (const auto& backing : initial_attachments) {
            const auto address = backing.surface.address;
            // An initial texture used only for sampling has no guest write.
            if (!plan.final_writers.contains(address)) continue;
            if (std::ranges::none_of(encoder.destinations(), [&](const FillEncoder::Destination& item) {
                    return item.address == address;
                }))
                drawn_without_fill.push_back(&backing);
        }
        payloads.resize(encoder.destinations().size() + drawn_without_fill.size());
        completion->resources.reserve(payloads.size());
        std::vector<RealtimeSurfaceWrite> tiled_writes;
        tiled_writes.reserve(payloads.size());
        for (size_t i = 0; i < encoder.destinations().size(); ++i) {
            const auto& destination = encoder.destinations()[i];
            const auto extent = plan.fills.extent(i);
            const auto* bytes = static_cast<const uint8_t*>(destination.buffer.contents);
            if (!bytes || destination.address != extent.address || destination.buffer.length != extent.size)
                throw reject("ordered_completion_extent_mismatch");
            const auto writer = plan.final_writers.at(extent.address);
            if (cache.optimized && writer.writer == SurfaceWriter::clear) {
                completion->resources.push_back({extent.address, {bytes, extent.size}, writer});
                continue;
            }
            if (tiled_flip && extent.address == flip_target.address) {
                const auto* guest = static_cast<const uint8_t*>(tiled_flip.contents);
                if (!guest || extent.size != tiled_flip.length || writer.writer != SurfaceWriter::draw)
                    throw reject("realtime_swizzle_output_failed");
                completion->resources.push_back({extent.address, {guest, extent.size}, writer});
                continue;
            }
            auto& payload = payloads[i];
            if (payload.size() != extent.size) payload = std::vector<uint8_t>(extent.size);
            if (writer.writer == SurfaceWriter::draw) {
                const auto& surface = plan.textures.at(extent.address);
                tiled_writes.push_back({surface, readback.pixels(surface), payload, {bytes, extent.size}});
            } else {
                std::memcpy(payload.data(), bytes, extent.size);
            }
            completion->resources.push_back({extent.address, payload, writer});
        }
        for (const auto* backing : drawn_without_fill) {
            const auto& surface = backing->surface;
            auto& payload = payloads.at(completion->resources.size());
            payload.resize(surface.size);
            tiled_writes.push_back({surface, readback.pixels(surface), payload, backing->bytes});
            completion->resources.push_back({surface.address, payload, plan.final_writers.at(surface.address)});
        }
        write_realtime_guest_surfaces(tiled_writes, tiled_flip != nil);
        completion->byte_storage = cache.completion_bytes;
        completion->labels = std::move(labels);
        completion->readback_us = elapsed_us(readback_start);
    }
    if (rgba) {
        rgba->resize(size_t(output.width) * output.height * 4);
        [textures.at(output.address) getBytes:rgba->data() bytesPerRow:output.width * 4
              fromRegion:MTLRegionMake2D(0,0,output.width,output.height) mipmapLevel:0];
    }
    if (completion_dir)
        export_completion(completion_dir, plan, capture, labels, capture_hash, manifest_hash,
                          receipt_hash, textures, encoder, initial_attachments);
    return 0;
}
}

int replay_ordered_frame(const SubmissionCapture& capture, std::span<const uint8_t> bytes,
                         const char* manifest_path, const char* registration_path, bool plan_only, size_t diagnostic_prefix,
                         const char* metal_pack_path, const char* storage_proof_path, bool validate_storage_only,
                         const char* completion_dir, OfflineReadback* readback) {
    @autoreleasepool {
        const auto root = std::filesystem::path(manifest_path).parent_path();
        const auto manifest_bytes = read(manifest_path);
        const auto manifest = json_bytes(manifest_bytes);
        const auto manifest_hash = digest(manifest_bytes);
        if (word(manifest[@"version"]) != 1) fail("unsupported_ordered_frame_manifest");
        NSString* capture_hash = digest(bytes);
        if (![capture_hash isEqual:manifest[@"capture_sha256"]]) fail("ordered_frame_capture_mismatch");
        const auto receipt_bytes = read(registration_path);
        const auto document = json_bytes(receipt_bytes);
        id embedded_receipt = document[@"submission_registration"];
        const auto registered = embedded_receipt ? object(embedded_receipt) : document;
        const bool has_receipt = embedded_receipt || registered[@"status"];
        if (has_receipt && ![@"matched" isEqual:registered[@"status"]])
            fail("ordered_registration_receipt_unmatched");
        if (capture.origin == Origin::live && !plan_only && !diagnostic_prefix &&
            !validate_storage_only && !has_receipt)
            fail("missing_ordered_registration_receipt");
        if (word(registered[@"version"]) != 1 || ![digest(bytes) isEqual:registered[@"capture_sha256"]])
            fail("ordered_registration_capture_mismatch");
        const ReplayRegistration registration{word(registered[@"handle"]), word(registered[@"slot"]),
            integer(registered[@"address"], (Address{1} << 48) - 1), word(registered[@"width"]),
            word(registered[@"height"]), word(registered[@"row_bytes"])};
        std::optional<RegistrationReceipt> receipt;
        if (has_receipt) receipt = read_registration_receipt(registered, capture, registration);
        const bool profile_control = [@"generated_profiles" isEqual:manifest[@"renderer"]];
        LinearImages linear_images;
        std::set<Address> used_linear_images;
        if (registered[@"sampled_backings"]) {
            if (!has_receipt || capture.origin != Origin::live || profile_control || diagnostic_prefix ||
                ![capture_hash isEqual:registered[@"capture_sha256"]])
                fail("linear_sampled_backing_requires_full_live_receipt");
            linear_images = read_linear_images(registered[@"sampled_backings"],
                                               std::filesystem::path(registration_path).parent_path());
        }
        InitialAttachments initial;
        if (registered[@"initial_attachments"]) {
            if (!receipt || !receipt->after_suspend || capture.origin != Origin::live || profile_control ||
                diagnostic_prefix || validate_storage_only || ![capture_hash isEqual:registered[@"capture_sha256"]])
                fail("initial_attachments_require_full_live_receipt");
            initial.read(registered[@"initial_attachments"], std::filesystem::path(registration_path).parent_path());
        }
        if (completion_dir && (capture.origin != Origin::live || profile_control || !has_receipt ||
                               plan_only || diagnostic_prefix || validate_storage_only))
            fail("ordered_completion_requires_full_live_replay");
        if (profile_control && diagnostic_prefix) fail("ordered_prefix_requires_compiled_artifacts");
        if (profile_control && capture.origin != Origin::generated) fail("ordered_profile_control_requires_generated_capture");
        if (!profile_control && manifest[@"renderer"] && ![@"compiled" isEqual:manifest[@"renderer"]])
            fail("unsupported_ordered_frame_renderer");
        if (!profile_control && (word(manifest[@"queue"]) != capture.queue_id ||
                                 word(manifest[@"sequence"]) != capture.sequence))
            fail("ordered_frame_capture_mismatch");
        std::optional<StorageProof> storage_proof;
        if (storage_proof_path) {
            if (profile_control) fail("compiled_storage_proof_requires_compiled_artifacts");
            if (!validate_storage_only && !plan_only && !metal_pack_path)
                fail("ordered_dynamic_storage_proof_requires_pack");
            storage_proof = load_storage_proof(storage_proof_path, capture, bytes, manifest_path,
                                               manifest, manifest_hash);
        }
        if (validate_storage_only) {
            if (!storage_proof) fail("missing_compiled_storage_proof");
            std::cerr << "storage_proof verified=true packet_word_offset=" << storage_proof->offset
                      << " array_element=" << storage_proof->array_element
                      << " exact_host_buffer_bytes=" << storage_proof->bytes << '\n';
            return 0;
        }
        NSDictionary* metal_pack = nil;
        NSArray* packed_draws = nil;
        std::filesystem::path pack_root;
        if (metal_pack_path) {
            if (profile_control) fail("ordered_metal_pack_requires_compiled_artifacts");
            pack_root = std::filesystem::path(metal_pack_path).parent_path();
            metal_pack = json_file(metal_pack_path);
            packed_draws = array(metal_pack[@"draws"], 128);
            if (word(metal_pack[@"version"]) != 1 || ![digest(bytes) isEqual:metal_pack[@"capture_sha256"]] ||
                ![manifest_hash isEqual:metal_pack[@"source_frame_sha256"]] ||
                word(metal_pack[@"queue"]) != capture.queue_id || word(metal_pack[@"sequence"]) != capture.sequence ||
                packed_draws.count != array(manifest[@"draws"], 128).count)
                fail("ordered_metal_pack_capture_mismatch");
        }
        std::vector<OrderedArtifact> artifacts;
        std::vector<Snapshot> snapshots;
        for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
        const auto entries = profile_control ? @[] : array(manifest[@"draws"], 128);
        // Offline imports have independent storage for each validated draw.
        // Intern exact library bytes so repeated draws share the same pipeline
        // cache as persistent replay. Keep charging the full per-draw budget.
        const auto by_bytes = [](const ReplayCache::LibraryBytes& a, const ReplayCache::LibraryBytes& b) {
            return *a < *b;
        };
        std::set<ReplayCache::LibraryBytes, decltype(by_bytes)> libraries(by_bytes);
        size_t artifact_budget = 64u * 1024 * 1024;
        const auto load_artifact = [&](NSDictionary* entry, const StorageProof* proof) {
            const auto vertex = object(entry[@"vertex"]);
            const auto fragment = object(entry[@"fragment"]);
            const auto vertex_spv = artifact_path(root, vertex[@"module"]);
            const auto vertex_json = artifact_path(root, vertex[@"reflection"]);
            const auto fragment_spv = artifact_path(root, fragment[@"module"]);
            const auto fragment_json = artifact_path(root, fragment[@"reflection"]);
            const char* paths[]{vertex_spv.c_str(), vertex_json.c_str(), fragment_spv.c_str(), fragment_json.c_str()};
            auto pair = read_compiled_draw_with_proof(digest(bytes), paths, proof);
            if (![digest(pair.vertex.spirv) isEqual:vertex[@"module_sha256"]] ||
                ![digest(pair.fragment.spirv) isEqual:fragment[@"module_sha256"]])
                fail("ordered_frame_artifact_identity_mismatch");
            const size_t size = (pair.vertex.spirv.size() + pair.fragment.spirv.size()) * sizeof(Word);
            if (size > artifact_budget) fail("ordered_frame_artifact_budget");
            artifact_budget -= size;
            return OrderedArtifact{std::move(pair), {}};
        };
        const OrderedFrameReplay plan(capture, registration,
            [&](const CommandEvent& draw, size_t index, const FillBatch& fills, const metal::ReplayWrites& writes) -> SampledSurfaces {
                if (profile_control) {
                    const auto fragment = resolve_draw_fragment(capture, draw, draw.require(0xa1b6));
                    const auto profiled = draw_surfaces(draw, fragment.profile);
                    SampledSurfaces samples{};
                    std::ranges::copy(profiled, samples.begin());
                    return samples;
                }
                if (index >= entries.count)
                    throw Error{"missing_ordered_draw_artifact", draw.offset, 0, 0, "packet"};
                const auto entry = object(entries[index]);
                if (word(entry[@"ordinal"]) != index + 1 ||
                    word(entry[@"packet_word_offset"]) != draw.offset ||
                    word(entry[@"first_vertex"]) != draw.first_vertex() ||
                    word(entry[@"vertex_count"]) != draw.count)
                    throw Error{"ordered_frame_artifact_identity_mismatch", draw.offset, 0, 0, "packet"};
                const id status = entry[@"status"];
                if ([@"unavailable" isEqual:status])
                    throw Error{"ordered_draw_artifact_unavailable", draw.offset, 0, 0, "packet"};
                const bool blocked = [@"blocked_inputs" isEqual:status];
                if (!blocked && ![@"available" isEqual:status])
                    throw Error{"invalid_ordered_draw_status", draw.offset, 0, 0, "packet"};
                const auto diagnostics = array(entry[@"missing_or_unsupported_inputs"]);
                if (blocked != (diagnostics.count != 0))
                    throw Error{"ordered_draw_status_mismatch", draw.offset, 0, 0, "packet"};
                const auto* proof = storage_proof && storage_proof->offset == draw.offset
                    ? &*storage_proof : nullptr;
                auto artifact = load_artifact(entry, proof);
                const auto& pair = artifact.draw;
                validate_compiled_draw(pair, capture, draw);
                if (pair.vertex.physical_addresses || pair.fragment.physical_addresses ||
                    pair.vertex.physical_address_abi || pair.fragment.physical_address_abi)
                    throw Error{"unsupported_metal_physical_address_abi", draw.offset, 0, 0, "renderer"};
                const PrimitiveViews views(draw, snapshots, FramePolicy::generic);
                const auto vertices = views.checked_vertices();
                writes.require_unchanged(views.vertex_descriptor_address(), 32, draw.offset);
                writes.require_unchanged(views.selectors_address(), 8, draw.offset);
                writes.require_unchanged(vertices.address, vertices.bytes.size(), draw.offset);
                (void)stage_resources(pair.vertex,
                    binding(pair.vertex, CompiledBindingKind::storage_buffer, CompiledBindingRole::guest_buffers, 0, draw.offset),
                    snapshots, fills, {views.viewport_buffer(), views.dimensions_buffer()}, draw.offset, &writes);
                if (proof) artifact.storage_proof = *proof;
                (void)ordered_fragment_resources(pair.fragment, draw, snapshots, fills, writes,
                                                   artifact.storage_proof ? &*artifact.storage_proof : nullptr);
                // Only a proof for this row's sole storage diagnostic may clear its block.
                if (blocked && !artifact.storage_proof)
                    throw Error{"ordered_draw_inputs_blocked", draw.offset, 0, 0, "packet"};
                const auto sampled = compiled_samples(pair.fragment, draw, snapshots, &writes, &linear_images);
                for (const auto address : sampled.linear)
                    if (address) used_linear_images.insert(address);
                if (metal_pack) {
                    artifact.library = load_pack_library(pack_root, metal_pack, object(packed_draws[index]),
                                                         entry, root, pair, proof);
                } else if (!plan_only) {
                    const std::filesystem::path translation = artifact_path(root, entry[@"metal_translation_manifest"]);
                    const auto meta = json_file(translation.c_str());
                    const auto library = artifact_path(translation.parent_path(), meta[@"metallib"]);
                    const char* metal_paths[]{library.c_str(), translation.c_str()};
                    artifact.library = load_translation(pair, metal_paths);
                }
                if (artifact.library.size() > artifact_budget) fail("ordered_frame_artifact_budget");
                artifact_budget -= artifact.library.size();
                if (!artifact.library.empty()) {
                    auto owned = std::make_shared<const std::vector<uint8_t>>(std::move(artifact.library));
                    artifact.stable_library = *libraries.insert(std::move(owned)).first;
                }
                artifact.sampler = sampled.sampler;
                artifact.linear = sampled.linear;
                artifacts.push_back(std::move(artifact));
                return sampled.images;
            }, diagnostic_prefix, initial.surfaces);
        for (const auto& surface : initial.surfaces) {
            const auto actual = plan.textures.find(surface.address);
            if (actual == plan.textures.end() || actual->second != surface) fail("unused_initial_attachment");
        }
        if (plan.complete && !profile_control && plan.draws.size() != entries.count) fail("extra_ordered_draw_artifact");
        const bool after_suspend = plan.reset_state == no_frame_reset_packet && receipt && receipt->after_suspend;
        if (plan.reset_state == no_frame_reset_packet && (!after_suspend || profile_control))
            fail("ordered_frame_missing_reset_provenance");
        validate_linear_images(plan, linear_images, used_linear_images, capture);
        if (receipt && plan.flip.offset != receipt->flip_offset)
            throw Error{"ordered_registration_receipt_flip_mismatch", plan.flip.offset, 0, 0, "packet"};
        if (receipt && plan.complete && plan.flip_writer.offset != receipt->attachment_offset)
            throw Error{"ordered_registration_receipt_writer_mismatch", plan.flip_writer.offset, 0, 0, "packet"};
        if (plan_only) {
            std::cerr << "ordered_plan validated=true draws=" << plan.draws.size()
                      << " fills=" << plan.fills.dispatches() << " flip_slot=" << plan.flip.buffer
                      << " width=" << plan.flip_target.width << " height=" << plan.flip_target.height
                      << " writer_offset=" << plan.flip_writer.offset
                      << " registration_receipt=" << (receipt ? "verified" : "absent")
                      << " target_version=" << plan.flip_writer.version << '\n';
            return 0;
        }

        std::vector<uint8_t> rgba;
        int rc;
        if (profile_control) {
            const ObservedBatch batch(capture);
            if (batch.draw_count() != plan.draws.size()) fail("ordered_profile_draw_count_mismatch");
            for (size_t i = 0; i < plan.draws.size(); ++i) {
                const auto& expected = plan.draws[i].versions;
                const auto& actual = batch.dependencies(i);
                if (expected.before != actual.before || expected.after != actual.after ||
                    !std::ranges::equal(std::span(expected.sampled).first(actual.sampled.size()), actual.sampled) ||
                    std::ranges::any_of(std::span(expected.sampled).subspan(actual.sampled.size()),
                                        [](const auto& sample) { return sample.has_value(); }))
                    throw Error{"ordered_profile_surface_version_mismatch", plan.draws[i].packet.offset, 0, 0, "packet"};
            }
            BatchRenderer renderer;
            rc = batch.run_target(renderer, plan.flip_target.address, rgba);
        } else {
            rc = run_ordered_compiled(plan, capture, artifacts, &rgba, completion_dir,
                                      capture_hash, manifest_hash, digest(receipt_bytes), after_suspend, linear_images, initial.views);
        }
        if (rc) {
            std::cerr << "reason=" << (rc == 77 ? "metal_unavailable" : "ordered_execution_failed") << " stage=renderer\n";
            return rc;
        }
        if (!plan.complete) {
            std::cerr << "ordered_prefix completed=true draws=" << plan.draws.size()
                      << " last_packet_word_offset=" << plan.draws.back().packet.offset
                      << " flip_readback=false\n";
            return 0;
        }
        const size_t expected_bytes = size_t(plan.flip_target.width) * plan.flip_target.height * 4;
        if (rgba.size() != expected_bytes) fail("invalid_ordered_readback_size");
        if (readback) {
            *readback = {plan.flip_target.width, plan.flip_target.height, std::move(rgba)};
            return 0;
        }
        std::cout.write(reinterpret_cast<const char*>(rgba.data()), rgba.size());
        if (!std::cout.flush()) fail("ordered_readback_output_failed");
        std::cerr << "ordered_frame completed=true draws=" << plan.draws.size()
                  << " fills=" << plan.fills.dispatches() << " groups=" << plan.groups.size()
                  << " width=" << plan.flip_target.width << " height=" << plan.flip_target.height
                  << " row_bytes=" << plan.flip_target.width * 4 << " bytes=" << rgba.size()
                  << " writer_offset=" << plan.flip_writer.offset << " target_version=" << plan.flip_writer.version
                  << " flip_slot=" << plan.flip.buffer << " queue=" << capture.queue_id << " sequence=" << capture.sequence
                  << " registration_receipt=" << (receipt ? "verified" : "absent")
                  << " presented=false\n";
        return 0;
    }
}

}

namespace ps5::gpu {
struct PersistentOrderedReplay::State {
    explicit State(bool optimized) : cache(optimized) {}
    ReplayCache cache;
};

PersistentOrderedReplay::PersistentOrderedReplay(bool optimized) : state(std::make_unique<State>(optimized)) {}
PersistentOrderedReplay::~PersistentOrderedReplay() = default;

OrderedReplayCompletion PersistentOrderedReplay::run(const SubmissionCapture& capture,
                                                      const OrderedReplayInput& input,
                                                      const ResolveDraw& resolve) {
    @autoreleasepool {
        const auto start = ReplayClock::now();
        state->cache.begin_frame();
        if (capture.origin != Origin::live) fail("ordered_completion_requires_full_live_replay");
        if (input.after_suspend && (capture.queue_id != 1 || capture.sequence <= 1))
            fail("ordered_registration_suspend_mismatch");

        LinearImages linear;
        size_t remaining = max_linear_image_bytes;
        if (input.sampled_backings.size() > 8) fail("ordered_texture_budget");
        for (const auto& backing : input.sampled_backings) {
            auto layout = linear_image_layout(backing.descriptor, 0);
            if (backing.bytes.size() != layout.size || layout.size > remaining)
                fail("linear_sampled_backing_extent_mismatch");
            remaining -= layout.size;
            layout.borrowed = backing.bytes;
            if (!linear.try_emplace(layout.address, std::move(layout)).second)
                fail("duplicate_linear_sampled_backing");
        }

        std::vector<Snapshot> snapshots;
        snapshots.reserve(capture.resources.size());
        for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
        std::vector<TiledSurface> initial;
        size_t initial_budget = 8u * 1024 * 1024;
        if (input.initial_attachments.size() > 8 || (!input.after_suspend && !input.initial_attachments.empty()))
            fail("invalid_initial_attachments");
        for (const auto& backing : input.initial_attachments) {
            const auto& surface = backing.surface;
            if (backing.bytes.size() != surface.size || surface.size > initial_budget)
                fail("invalid_initial_attachment_extent");
            initial_budget -= surface.size;
            initial.push_back(surface);
        }
        CompiledDrawBindings bindings(capture, state->cache.optimized);
        std::vector<OrderedArtifact> artifacts;
        std::set<Address> used;
        size_t budget = 64u * 1024 * 1024;
        const OrderedFrameReplay plan(capture, input.registration,
            [&](const CommandEvent& packet, size_t index, const FillBatch&, const metal::ReplayWrites& writes) {
                auto artifact = resolve(packet, index);
                const auto& compiled = artifact.shared_draw ? *artifact.shared_draw : artifact.draw;
                if (artifact.shared_draw) {
                    if (!state->cache.optimized) fail("shared_realtime_draw_disabled");
                    // Validate the entries we actually render, never substitute
                    // the current packet's shader addresses for the cached ones.
                    artifact.draw.vertex.guest_entry = compiled.vertex.guest_entry;
                    artifact.draw.fragment.guest_entry = compiled.fragment.guest_entry;
                    if (!artifact.shared_range_matches())
                        throw Error{"compiled_draw_packet_mismatch", packet.offset, 0, 0, "packet"};
                }
                bindings.validate(artifact.draw, packet);
                if (!artifact.library || artifact.library->empty())
                    throw Error{"ordered_pack_translation_unavailable", packet.offset, 0, 0, "packet"};
                const size_t code_bytes = compiled.vertex.spirv.size() * sizeof(Word) +
                    compiled.fragment.spirv.size() * sizeof(Word);
                if (code_bytes > budget || artifact.library->size() > budget - code_bytes)
                    fail("ordered_frame_artifact_budget");
                budget -= code_bytes + artifact.library->size();
                const auto sampled = compiled_samples(compiled.fragment, packet, snapshots, &writes, &linear,
                                                       &state->cache, artifact.library);
                std::optional<StorageProof> proof;
                if (artifact.storage) {
                    const auto [element, bytes] = *artifact.storage;
                    const auto& module = compiled.fragment;
                    const auto& ssbo = binding(module, CompiledBindingKind::storage_buffer,
                                               CompiledBindingRole::guest_buffers, 65, packet.offset);
                    if (element >= ssbo.count || ssbo.guest_descriptor.size() != ssbo.count * 4ull ||
                        ssbo.buffer_read_bound.size() != ssbo.count || ssbo.buffer_read_bound[element] ||
                        !bytes || Address(ssbo.guest_descriptor[element * 4 + 2]) * 16 != bytes ||
                        !state->cache.verify_storage_guard(artifact.library, module.spirv, element))
                        throw Error{"compiled_storage_proof_binding_mismatch", packet.offset, 0, 0, "renderer"};
                    proof = StorageProof{static_cast<Word>(packet.offset), element, bytes, nil, nil};
                }
                artifacts.push_back({std::move(artifact.draw), {}, sampled.sampler, proof,
                                     sampled.linear, std::move(artifact.library), std::move(artifact.shared_draw)});
                for (const auto address : sampled.linear)
                    if (address) used.insert(address);
                return sampled.images;
            }, 0, initial, state->cache.optimized ? input.admitted : nullptr);
        for (const auto& surface : initial) {
            const auto actual = plan.textures.find(surface.address);
            // plan.textures includes both validated samples and render targets.
            if (actual == plan.textures.end() || actual->second != surface)
                fail("unused_initial_attachment");
        }
        const bool after_suspend = plan.reset_state == no_frame_reset_packet && input.after_suspend;
        if (plan.reset_state == no_frame_reset_packet && !after_suspend)
            fail("ordered_frame_missing_reset_provenance");
        validate_linear_images(plan, linear, used, capture);
        if (plan.flip.offset != input.flip_offset)
            throw Error{"ordered_registration_receipt_flip_mismatch", plan.flip.offset, 0, 0, "packet"};
        if (plan.flip_writer.offset != input.writer_offset)
            throw Error{"ordered_registration_receipt_writer_mismatch", plan.flip_writer.offset, 0, 0, "packet"};

        OrderedReplayCompletion output;
        output.queue = capture.queue_id;
        output.sequence = capture.sequence;
        output.flip = plan.flip;
        output.surface = plan.flip_target;
        output.writer = plan.flip_writer;
        output.plan_us = elapsed_us(start);
        const int rc = run_ordered_compiled(plan, capture, artifacts, nullptr, nullptr, nil, nil, nil,
                                            after_suspend, linear, input.initial_attachments, &state->cache, &output, input.async_gpu, input.display, input.observe_fragment);
        if (rc) throw Error{rc == 77 ? "metal_unavailable" : "ordered_execution_failed", 0, 0, 0, "renderer"};
        return output;
    }
}
}

namespace ps5::gpu {
bool ArtifactReadSet::current() const {
    if (files.empty()) return false;
    for (const auto& [path, hash] : files)
        if (content_hash(read(path.c_str())) != hash) return false;
    return true;
}

std::vector<OrderedReplayArtifact> import_realtime_shader_artifacts(
    const SubmissionCapture& capture, std::span<const uint8_t> bytes, const char* manifest_path,
    const char* pack_path, const char* storage_proof_path,
    const char* expected_pack, const char* expected_toolchain, ArtifactReadSet* dependencies) {
    RecordImport scope(dependencies);
    @autoreleasepool {
        const auto root = std::filesystem::path(manifest_path).parent_path();
        const auto pack_root = std::filesystem::path(pack_path).parent_path();
        const auto manifest_bytes = read(manifest_path);
        const auto manifest = json_bytes(manifest_bytes);
        const auto pack_bytes = read(pack_path);
        const auto pack = json_bytes(pack_bytes);
        if ((expected_pack && ![digest(pack_bytes) isEqual:[NSString stringWithUTF8String:expected_pack]]) ||
            (expected_toolchain && ![[NSString stringWithUTF8String:expected_toolchain] isEqual:pack[@"toolchain_sha256"]]))
            fail("realtime_prewarm_identity_mismatch");
        const auto manifest_hash = digest(manifest_bytes);
        const auto capture_hash = digest(bytes);
        // The input bytes are immutable for the whole import. Use the very
        // same capture hash already checked against both manifests.
        const auto current = [&](NSDictionary* document) {
            return word(document[@"version"]) == 1 && word(document[@"queue"]) == capture.queue_id &&
                word(document[@"sequence"]) == capture.sequence &&
                [capture_hash isEqual:document[@"capture_sha256"]];
        };
        const auto entries = array(manifest[@"draws"], 128);
        const auto packed = array(pack[@"draws"], 128);
        if (!current(manifest) || !current(pack) || ![manifest_hash isEqual:pack[@"source_frame_sha256"]] ||
            entries.count != packed.count)
            fail("ordered_metal_pack_capture_mismatch");

        std::optional<StorageProof> proof;
        if (storage_proof_path)
            proof = load_storage_proof(storage_proof_path, capture, bytes, manifest_path, manifest, manifest_hash);

        std::vector<Snapshot> snapshots;
        for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
        const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
                                                          capture.commands.address, FramePolicy::generic);
        std::vector<OrderedReplayArtifact> result;
        size_t budget = 64u * 1024 * 1024;
        for (const auto& event : frame.events) {
            const auto* packet = std::get_if<CommandEvent>(&event);
            if (!packet || packet->kind != CommandKind::draw) continue;
            const auto i = result.size();
            if (i >= entries.count) fail("missing_ordered_draw_artifact");
            const auto entry = object(entries[i]);
            const auto* range_proof = proof && proof->offset == packet->offset ? &*proof : nullptr;
            const auto diagnostics = array(entry[@"missing_or_unsupported_inputs"]);
            if (word(entry[@"ordinal"]) != i + 1 || word(entry[@"packet_word_offset"]) != packet->offset ||
                word(entry[@"first_vertex"]) != packet->first_vertex() || word(entry[@"vertex_count"]) != packet->count)
                fail("ordered_frame_artifact_identity_mismatch");
            if (range_proof ? ![@"blocked_inputs" isEqual:entry[@"status"]] || diagnostics.count != 1
                            : ![@"available" isEqual:entry[@"status"]] || diagnostics.count != 0)
                throw Error{"ordered_draw_artifact_unavailable", packet->offset, 0, 0, "packet"};
            const auto vertex = object(entry[@"vertex"]), fragment = object(entry[@"fragment"]);
            const auto vs = artifact_path(root, vertex[@"module"]), vm = artifact_path(root, vertex[@"reflection"]);
            const auto fs = artifact_path(root, fragment[@"module"]), fm = artifact_path(root, fragment[@"reflection"]);
            const char* stage_paths[]{vs.c_str(), vm.c_str(), fs.c_str(), fm.c_str()};
            auto draw = read_compiled_draw_with_proof(capture_hash, stage_paths, range_proof);
            validate_compiled_draw(draw, capture, *packet);
            if (![digest(draw.vertex.spirv) isEqual:vertex[@"module_sha256"]] ||
                ![digest(draw.fragment.spirv) isEqual:fragment[@"module_sha256"]])
                fail("ordered_frame_artifact_identity_mismatch");
            bool reusable = false;
            std::optional<Word> basis;
            auto library = load_pack_library(pack_root, pack, object(packed[i]), entry, root, draw, range_proof, &reusable,
                packet->get(0xc242) == 4 ? &basis : nullptr);
            const size_t code_bytes = (draw.vertex.spirv.size() + draw.fragment.spirv.size()) * sizeof(Word);
            if (code_bytes > budget || library.size() > budget - code_bytes) fail("ordered_frame_artifact_budget");
            budget -= code_bytes + library.size();
            std::optional<OrderedStorageRange> storage;
            if (range_proof) storage = OrderedStorageRange{range_proof->array_element, range_proof->bytes};
            result.push_back({std::move(draw), std::make_shared<const std::vector<uint8_t>>(std::move(library)),
                              storage, {}, reusable, basis});
        }
        if (result.size() != entries.count) fail("extra_ordered_draw_artifact");
        return result;
    }
}
}

namespace ps5::gpu {
namespace {
// Explicit host-provided shader packs only. Guest bytes never supply MSL.
struct IndexedStage {
    StageInput input;
    StageBindings<29> bindings{};
    Word flattened_index{};
    IndexedStageResources resources;
    IndexedMeshResources mesh{};
    std::array<Word,3> local{};
    // Flat descriptor order is 2D, 2D array, then volume. Reflection
    // assigns independent Metal texture and sampler slot namespaces.
    std::vector<Word> texture_slots;
    std::vector<uint64_t> sampler_masks;
    std::vector<bool> unsigned_textures, array_textures;
    Word sampler_base{};
    bool sampled_only{};
    id<MTLFunction> function;
};

#include "indexed_mesh_metal.inc"

// Only trusted, hash-checked indexed MSL reaches this helper. Math mode is
// the sole non-default compiler option. Keep entry resolution, specialization
// and pipeline validation local to each draw or dispatch.
id<MTLLibrary> indexed_library(id<MTLDevice> device, std::span<const uint8_t> source) {
    if (@available(macOS 15, *)) {
        static IndexedLibraryCache<id<MTLDevice>,id<MTLLibrary>,MTLMathMode> cache;
        constexpr auto mode = MTLMathModeSafe;
        return cache.get(device,mode,source,[&]() -> id<MTLLibrary> {
            NSString* text = [[NSString alloc] initWithBytes:source.data() length:source.size()
                                                 encoding:NSUTF8StringEncoding];
            if (!text) fail("invalid_indexed_translation");
            auto options = [MTLCompileOptions new];
            options.mathMode = mode;
            auto library = [device newLibraryWithSource:text options:options error:nil];
            return library.device == device ? library : nil;
        });
    }
    fail("indexed_math_mode_unavailable");
}

IndexedStage load_indexed_stage(id<MTLDevice> device, NSString* hash, const SubmissionCapture& capture,
                                const IndexedDrawStep& draw, std::span<const Snapshot> memory,
                                const std::filesystem::path& dir, NSDictionary* manifest, CompiledStage kind,
                                std::optional<IndexedStreamPosition> position) {
    const bool vertex = kind == CompiledStage::vertex;
    const bool mesh = kind == CompiledStage::mesh;
    const std::string name = vertex ? "vertex" : mesh ? "mesh" : "fragment";
    const auto file = [&](const char* suffix) { return dir / (name + suffix); };
    auto expected = [&](const char* suffix) -> NSString* {
        NSString* key = [NSString stringWithUTF8String:(name + suffix).c_str()];
        id value = manifest[key];
        if (![value isKindOfClass:[NSString class]] || [value length] != 64)
            fail("invalid_indexed_manifest");
        return value;
    };
    IndexedStage result{};
    auto& input = result.input;
    input = stage(hash, kind, file(".spv").c_str(), file(".json").c_str(), expected(".json"), {}, &draw, position);
    const auto& module = input.module;
    const auto program = bind_indexed_program(capture.resources,draw,(vertex || mesh) ?
        IndexedProgramStage::primitive : IndexedProgramStage::pixel);
    if (input.queue != capture.queue_id || input.sequence != capture.sequence ||
        program.entry != module.guest_entry || module.physical_addresses != mesh ||
        module.push_constants.size() > result.bindings.push.size())
        fail("indexed_stage_identity");
    for (const auto& [address, data] : {std::pair{program.header_address, program.header},
                                       std::pair{program.code_address, program.code}})
        if (!std::ranges::equal(data, resource_range(address, data.size(), memory)))
            fail("changed_indexed_shader");
    std::optional<IndexedPixelLayout> layout;
    std::vector<std::array<Word,4>> constants;
    if (!mesh) {
        // bind_indexed_program checked the relocated user section. A
        // declared extension cannot fall back to direct descriptor search.
        Address user{};
        std::memcpy(&user,program.header.data()+8,sizeof(user));
        if (user) {
            const auto offset = user - program.header_address;
            if (program.header[offset+40] || program.header[offset+41]) {
                layout = vertex ? indexed_vertex_layout(program.header_address,program.header) :
                                  indexed_pixel_layout(program.header_address,program.header);
                if (!layout) fail(vertex ? "invalid_indexed_vertex_layout" : "invalid_indexed_pixel_layout");
                const auto users = graphics_users(draw,vertex);
                if (layout->pointer+2 > users.words.size()) fail(vertex ? "invalid_indexed_vertex_pointer" : "invalid_indexed_pixel_pointer");
                const Address base = users.words[layout->pointer] |
                    (Address(users.words[layout->pointer+1]) << 32);
                std::vector<Snapshot> initial;
                for (const auto& r : capture.resources) initial.push_back({r.address,r.bytes});
                const auto size = layout->words*4;
                if (!std::ranges::equal(resource_range(base,size,initial),resource_range(base,size,memory)))
                    fail(vertex ? "changed_indexed_vertex_table" : "changed_indexed_pixel_table");
                constants = indexed_sampler_constants(program.instructions());
            } else if (!vertex && position && std::ranges::any_of(module.bindings, [](const auto& b) {
                return b.role == CompiledBindingRole::guest_images && b.binding == 68 &&
                       std::ranges::find(b.image_samplers, 0) != b.image_samplers.end();
            })) {
                layout = captured_pixel_layout(program.header_address,program.header);
                if (!layout || layout->words) fail("invalid_indexed_pixel_layout");
            } else if (vertex && position && !draw.indices.automatic) {
                const auto fetch = indexed_fetch_layout(program.header_address,program.header);
                if (fetch && !fetch->semantics.empty()) {
                    layout = indexed_vertex_layout(program.header_address,program.header);
                } else if (fetch) {
                    layout = indexed_vertex_layout(program.header_address,program.header);
                    if (!layout || layout->words || !module.vertex_attributes.empty())
                        fail("invalid_indexed_vertex_layout");
                }
            }
        }
    }
    if (!vertex && !mesh && !layout && !module.specialization.empty())
        constants = indexed_sampler_constants(program.instructions());
    if (mesh) {
        const auto code = program.instructions();
        if (code.size()%4) fail("invalid_mesh_code_size");
        // Forward branch targets are validated against the full entry.
        if (code.empty() || code.size()>max_compiled_draw_bytes) fail("invalid_mesh_code_size");
        std::vector<Word> isa(code.size()/4);
        std::memcpy(isa.data(),code.data(),code.size());
        result.mesh = indexed_mesh_resources(module,draw,isa,memory,input.buffer_active,input.flat_active);
    }
    else result.resources = resolve_indexed_stage_resources(module,draw,memory,layout ? &*layout : nullptr,
        constants,input.image_active,input.sampler_active,input.buffer_active);
    const auto abi_data = read(file(".abi.json").c_str());
    const auto source = read(file(".metal").c_str());
    if (![digest(module.spirv) isEqual:expected(".spv")] ||
        ![digest(abi_data) isEqual:expected(".abi.json")] ||
        ![digest(source) isEqual:expected(".metal")])
        fail("indexed_pack_hash_mismatch");
    const auto abi = json_bytes(abi_data);
    if (id native = abi[@"native_barycentric"]) {
        const auto topology = register_value(draw.registers,0xc242);
        if (!boolean(native) || kind != CompiledStage::fragment || draw.indices.automatic ||
            topology != Word(PrimitiveTopology::triangle_list) || !device.supportsShaderBarycentricCoordinates)
            fail("unsupported_indexed_barycentric");
    }
    NSString* entry = vertex ? @"vertex_main" : mesh ? @"mesh_main" : @"fragment_main";
    if (mesh) {
        result.local = indexed_mesh_abi(abi,draw,result);
    } else {
        // The stage resolver proved the user payload and layer specialization.
        // ShaderData replaces push slot zero, so storage begins at index zero.
        auto& slots = result.bindings;
        if (!vertex && result.resources.buffers.size() >= 25) slots.size_table = 30;
        const auto data = std::ranges::find(module.bindings,CompiledBindingRole::shader_data,&CompiledBinding::role);
        if (data != module.bindings.end()) {
            if (vertex || abi[@"push_constant"] != NSNull.null || word(abi[@"buffer_size_table_index"]) != slots.size_table ||
                data->guest_descriptor.empty()) fail("indexed_shader_data_abi");
            slots.shader_data = data->guest_descriptor;
            slots.storage_base = 0;
            slots.shader_data_index = Word(result.resources.buffers.size());
        } else if ((!vertex || layout) && !module.bindings.empty() && abi[@"push_constant"] == NSNull.null &&
                   abi[@"buffer_size_table_index"] == NSNull.null &&
                   std::ranges::all_of(module.bindings, [](const auto& binding) {
                       return binding.kind == CompiledBindingKind::sampled_image ||
                              binding.kind == CompiledBindingKind::sampler;
                   })) {
            // The compiler consumed all user words to resolve descriptors.
            // The authenticated Metal entry has only texture/sampler slots.
            result.sampled_only = true;
        } else if (module.bindings.empty() && module.push_constants.empty()) {
            if (abi[@"push_constant"] != NSNull.null || abi[@"buffer_size_table_index"] != NSNull.null)
                fail("indexed_empty_stage_abi");
        } else {
            const auto push = object(abi[@"push_constant"]);
            if (word(abi[@"buffer_size_table_index"]) != slots.size_table ||
                word(push[@"metal_index"]) || word(push[@"declared_bytes"]) != 128)
                fail("indexed_translation_abi");
        }
        if (![entry isEqual:abi[@"entry_point"]] ||
            array(abi[@"resources"],16).count != module.bindings.size())
            fail("indexed_translation_abi");
        std::set<Word> consumed;
        std::array<bool,128> used_textures{};
        std::array<Word,4> image_base{};
        const Word base = vertex ? 0 : 65;
        auto image_group = [base](Word slot) {
            switch (slot-base) {
            case 3: return 0;
            case 4: return 1;
            case 7: return 2;
            case 10: return 3;
            default: fail("indexed_texture_binding");
            }
        };
        for (id item in array(abi[@"resources"],16)) {
            auto b = object(item);
            const auto slot = word(b[@"binding"]);
            auto it = std::ranges::find(module.bindings,slot,&CompiledBinding::binding);
            if (word(b[@"set"]) || it == module.bindings.end() || !consumed.insert(slot).second ||
                word(b[@"count"]) != it->count) fail("indexed_translation_resource");
            const bool storage = it->kind == CompiledBindingKind::storage_buffer;
            NSString* type = storage ? @"storage_buffer" :
                (it->kind == CompiledBindingKind::sampled_image ? @"sampled_image" : @"sampler");
            const auto index = word(b[@"metal_index"]);
            const bool shader_data = it->role == CompiledBindingRole::shader_data;
            const bool flat = it->role == CompiledBindingRole::flattened_srt;
            if (![type isEqual:b[@"type"]] || boolean(b[@"needs_byte_size"]) != (storage && !shader_data && !flat))
                fail("indexed_translation_slot");
            if (storage) {
                if (flat || (shader_data && !indexed_mesh_route(draw) && !draw.indices.automatic)) {
                    const auto minimum = word(b[@"minimum_dwords"]);
                    if (!minimum || minimum > it->guest_descriptor.size()) fail("indexed_auxiliary_extent");
                }
                if (flat) {
                    // The resolver proved the flattened order against the guest table.
                    if (!layout || !slots.shader_data.empty() || index >= 25 ||
                        index != slots.storage_base+result.resources.buffers.size() ||
                        it->guest_descriptor.size() != layout->words)
                        fail("indexed_srt_slot");
                    result.flattened_index = index;
                } else if (index != (shader_data ? slots.shader_data_index : slots.storage_base))
                    fail("indexed_translation_slot");
            } else if (it->kind == CompiledBindingKind::sampled_image) {
                NSString* shape = slot == base+7 ? @"3d" : slot == base+4 ? @"2d_array" : @"2d";
                NSString* scalar = slot == base+10 ? @"uint" : @"float";
                if (![shape isEqual:b[@"shape"]] || ![scalar isEqual:b[@"sample_scalar"]] ||
                    index >= used_textures.size() || it->count > used_textures.size()-index)
                    fail("indexed_texture_slot");
                for (Word i=0; i<it->count; ++i)
                    if (std::exchange(used_textures[index+i],true)) fail("indexed_texture_overlap");
                image_base[image_group(slot)] = index;
            } else {
                if (index >= indexed_sampler_limit || it->count > indexed_sampler_limit-index) fail("indexed_sampler_slot");
                result.sampler_base = index;
            }
        }
        for (Word slot : {base+3,base+4,base+7,base+10}) {
            auto it = std::ranges::find(module.bindings,slot,&CompiledBinding::binding);
            if (it == module.bindings.end()) continue;
            for (Word i=0; i<it->count; ++i) {
                result.texture_slots.push_back(image_base[image_group(slot)]+i);
                result.sampler_masks.push_back(it->image_samplers[i]);
                result.unsigned_textures.push_back(slot == base+10);
                result.array_textures.push_back(slot == base+4);
            }
        }
    }
    auto& bindings = result.bindings;
    std::ranges::copy(module.push_constants,bindings.push.begin());
    for (const auto& b : result.resources.buffers) {
        if (bindings.buffer_count == bindings.buffers.size() || b.bytes.size() > max_submission_bytes)
            fail("indexed_storage_budget");
        bindings.sizes[bindings.storage_base+bindings.buffer_count] = Word(b.bytes.size());
        bindings.buffers[bindings.buffer_count++] = b.bytes;
    }
    auto library = indexed_library(device,source);
    const auto type = vertex ? MTLFunctionTypeVertex : mesh ? MTLFunctionTypeMesh : MTLFunctionTypeFragment;
    result.function = native_metal::resolve(device,library,entry,type);
    if (!result.function) fail("indexed_stage_compile");
    if (!module.specialization.empty()) {
        auto values = [MTLFunctionConstantValues new];
        for (MTLFunctionConstant* c in result.function.functionConstantsDictionary.allValues) {
            auto it = std::ranges::find(module.specialization,c.index,&CompiledSpecialization::id);
            if (it == module.specialization.end() || c.type != MTLDataTypeUInt)
                fail("invalid_indexed_specialization");
            [values setConstantValue:&it->value type:c.type atIndex:c.index];
        }
        result.function = [library newFunctionWithName:entry constantValues:values error:nil];
        if (!result.function || result.function.functionType != type) fail("indexed_specialization");
    }
    return result;
}

id<MTLTexture> indexed_texture_uma(id<MTLDevice> device, const IndexedSurface& s, bool present = false) {
    MTLPixelFormat format;
    switch (s.format) {
    case IndexedSurfaceFormat::bgra8_unorm: format = MTLPixelFormatBGRA8Unorm; break;
    case IndexedSurfaceFormat::rgb10a2_unorm: format = MTLPixelFormatRGB10A2Unorm; break;
    case IndexedSurfaceFormat::rgba8_unorm: format = MTLPixelFormatRGBA8Unorm; break;
    case IndexedSurfaceFormat::bgra8_srgb: format = MTLPixelFormatBGRA8Unorm_sRGB; break;
    case IndexedSurfaceFormat::rg11b10_float: format = MTLPixelFormatRG11B10Float; break;
    case IndexedSurfaceFormat::rgba16_float: format = MTLPixelFormatRGBA16Float; break;
    case IndexedSurfaceFormat::rgba32_float: format = MTLPixelFormatRGBA32Float; break;
    case IndexedSurfaceFormat::r8_unorm: format = MTLPixelFormatR8Unorm; break;
    case IndexedSurfaceFormat::r32_float: format = MTLPixelFormatR32Float; break;
    case IndexedSurfaceFormat::rg16_unorm: format = MTLPixelFormatRG16Unorm; break;
    case IndexedSurfaceFormat::rg16_float: format = MTLPixelFormatRG16Float; break;
    }
    auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:s.width height:s.height mipmapped:NO];
    if (s.arrayed) {
        d.textureType = MTLTextureType2DArray;
        d.arrayLength = 1;
    }
    d.storageMode = MTLStorageModeShared;
    d.usage = s.target ? MTLTextureUsageRenderTarget : MTLTextureUsageShaderRead;
    if (present) d.usage |= MTLTextureUsageShaderRead;
    auto t = [device newTextureWithDescriptor:d];
    if (!t || s.linear.size() != size_t(s.width)*s.height*s.pixel_bytes()) fail("indexed_surface_allocation");
    [t replaceRegion:MTLRegionMake2D(0,0,s.width,s.height) mipmapLevel:0 slice:0
           withBytes:s.linear.data() bytesPerRow:s.width*s.pixel_bytes() bytesPerImage:s.linear.size()];
    return t;
}

// AnyPS5 exposes cube faces to the translated shader as Image2DArray.
bool indexed_array_view(Word control) {
    return control >> 28 == 13 || control == 0xb0100f2e || control == 0xb1b803ac;
}

// Registered Standard64KB BGRA sRGB views use the same verified tail
// layout as the scoped capture path. All levels are supplied by the guest.
id<MTLTexture> indexed_sampled_uma(id<MTLDevice> device, const std::array<Word,8>& d,
                                   std::span<const Snapshot> memory, bool& mipmapped) {
    mipmapped = false;
    if ((d[3] >> 28) == 10) {
        const auto volume = [&] {
            if (((d[1]>>20)&511)!=50) return indexed_sampled_volume(d,memory);
            const auto v = indexed_packed_volume(d);
            return IndexedSampledVolume{v.slice.width,v.slice.height,v.depth,
                indexed_packed_volume_linear(v,memory),IndexedSampledVolume::Format::rgb10a2_unorm};
        }();
        auto desc = [MTLTextureDescriptor new];
        desc.textureType = MTLTextureType3D;
        switch (volume.format) {
        case IndexedSampledVolume::Format::rgb10a2_unorm: desc.pixelFormat = MTLPixelFormatRGB10A2Unorm; break;
        case IndexedSampledVolume::Format::r16_float: desc.pixelFormat = MTLPixelFormatR16Float; break;
        case IndexedSampledVolume::Format::rgba16_float: desc.pixelFormat = MTLPixelFormatRGBA16Float; break;
        case IndexedSampledVolume::Format::rgba8_unorm: desc.pixelFormat = MTLPixelFormatRGBA8Unorm; break;
        }
        desc.width = volume.width;
        desc.height = volume.height;
        desc.depth = volume.depth;
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        auto texture = [device newTextureWithDescriptor:desc];
        if (!texture) fail("indexed_volume_allocation");
        const size_t row = volume.row_bytes();
        [texture replaceRegion:MTLRegionMake3D(0,0,0,volume.width,volume.height,volume.depth)
                   mipmapLevel:0 slice:0 withBytes:volume.linear.data()
                   bytesPerRow:row bytesPerImage:row*volume.height];
        return texture;
    }
    auto sampled = [&](MTLPixelFormat format, Word width, Word height, Word layers,
                       size_t row, size_t slice, std::span<const uint8_t> bytes) {
        const bool array = indexed_array_view(d[3]);
        if (!layers || layers > 2048 || bytes.size() != slice*layers) fail("indexed_texture_shape");
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                             width:width height:height mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        // The T# selects zero for RGB and the single UNORM channel for
        // alpha. Preserve the guest R8 bytes without expanding the texture.
        if (d[3] == 0x90900800) {
            if (format != MTLPixelFormatR8Unorm || array) fail("indexed_texture_shape");
            desc.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero,
                MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleRed);
        }
        if (array) {
            desc.textureType = MTLTextureType2DArray;
            desc.arrayLength = layers;
        }
        auto texture = [device newTextureWithDescriptor:desc];
        if (!texture) fail("indexed_texture_allocation");
        for (Word layer=0; layer<layers; ++layer)
            [texture replaceRegion:MTLRegionMake2D(0,0,width,height) mipmapLevel:0 slice:layer
                withBytes:bytes.data()+slice*layer bytesPerRow:row bytesPerImage:slice];
        return texture;
    };
    if (d[3] == 0xb1b803ac) {
        // The sampled cube exposes levels 0..8 as a six-layer 2D array.
        // Preserve guest-authored lower levels, including the packed tail.
        const auto view = indexed_packed_cube(d,memory);
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG11B10Float
                     width:view.width height:view.height mipmapped:YES];
        desc.textureType = MTLTextureType2DArray;
        desc.arrayLength = view.depth;
        desc.mipmapLevelCount = 1 + ((d[3] >> 16) & 15);
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        auto texture = [device newTextureWithDescriptor:desc];
        if (!texture) fail("indexed_texture_allocation");
        for (Word level=0; level<desc.mipmapLevelCount; ++level) {
            const Word width = view.width >> level, height = view.height >> level;
            const size_t row = size_t(width)*view.texel_bytes, slice = row*height;
            const auto linear = indexed_packed_cube_level(view,level);
            if (!slice || linear.size()!=slice*view.depth) fail("indexed_texture_shape");
            for (Word face=0; face<view.depth; ++face)
                [texture replaceRegion:MTLRegionMake2D(0,0,width,height) mipmapLevel:level slice:face
                    withBytes:linear.data()+slice*face bytesPerRow:row bytesPerImage:slice];
        }
        mipmapped = true;
        return texture;
    }
    if (d[3] == 0xb0100f2e) {
        const auto layout = indexed_unit_bgra_cube(d);
        const auto data = resource_range(layout.address,layout.bytes,memory);
        // AnyPS5 GuestTextureResource exposes cube slices as Image2DArray.
        std::array<uint8_t,24> texels{};
        for (size_t slice=0; slice<6; ++slice)
            std::memcpy(texels.data()+slice*4,data.data()+slice*256,4);
        return sampled(MTLPixelFormatBGRA8Unorm,1,1,6,4,4,texels);
    }
    if (indexed_r16_chain_control(d[3])) {
        const auto chain = indexed_r16_chain(d);
        const auto raw = resource_range(chain.address,chain.bytes,memory);
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Float
               width:chain.width height:chain.height mipmapped:YES];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        desc.mipmapLevelCount = std::bit_width(chain.width)-1;
        auto texture = [device newTextureWithDescriptor:desc];
        if (!texture) fail("indexed_texture_allocation");
        for (Word i=0; i<desc.mipmapLevelCount; ++i) {
            const auto mip = indexed_r16_mip(chain.address,i,chain.bytes);
            std::vector<uint8_t> pixels(size_t(mip.width)*mip.height*2);
            for (Word y=0; y<mip.height; ++y)
                for (Word x=0; x<mip.width; ++x)
                    std::memcpy(pixels.data()+(size_t(y)*mip.width+x)*2,raw.data()+mip.offset(x,y),2);
            [texture replaceRegion:MTLRegionMake2D(0,0,mip.width,mip.height) mipmapLevel:i
                withBytes:pixels.data() bytesPerRow:mip.width*2];
        }
        mipmapped = true;
        return texture;
    }
    if (d[3] == 0x909003ac && indexed_float_sample_control(d)) {
        const auto layout = indexed_float_sample_ranges(d);
        const Word width = 1+(d[1]>>30)+((d[2]&4095)<<2), height = 1+(d[2]>>14);
        const auto raw = resource_range(layout.address,layout.bytes,memory);
        std::vector<uint8_t> bytes(size_t(width)*height*4);
        for (Word y=0; y<height; ++y)
            for (Word x=0; x<width; ++x)
                std::memcpy(bytes.data()+(size_t(y)*width+x)*4,raw.data()+standard_texel_offset<128>(width,x,y),4);
        return sampled(MTLPixelFormatRG11B10Float,width,height,1,width*4,bytes.size(),bytes);
    }
    if (d[3] == 0x90900fac && indexed_float_sample_control(d)) {
        const auto layout = indexed_float_sample_ranges(d);
        const Word width = 1+(d[1]>>30)+((d[2]&4095)<<2), height = 1+(d[2]>>14);
        const auto bytes = indexed_half4_linear(width,height,resource_range(layout.address,layout.bytes,memory));
        return sampled(MTLPixelFormatRGBA16Float,width,height,1,width*8,bytes.size(),bytes);
    }
    if (indexed_mip_control(d[3])) {
        const auto layout = indexed_mip_layout(d);
        const auto raw = resource_range(layout.address,layout.bytes,memory);
        if (layout.format == IndexedMipFormat::rgba16_float) {
            const auto bytes = indexed_mip_level(layout,raw,0);
            return sampled(MTLPixelFormatRGBA16Float,layout.width,layout.height,1,
                           layout.width*8,bytes.size(),bytes);
        }
        const bool bgra = layout.format == IndexedMipFormat::bgra8_unorm ||
                          layout.format == IndexedMipFormat::bgra8_srgb;
        if (!bgra && !device.supportsBCTextureCompression) fail("unsupported_indexed_bc_device");
        const bool bc1 = layout.format == IndexedMipFormat::bc1_srgb ||
                         layout.format == IndexedMipFormat::bc1_unorm;
        const auto format = layout.format == IndexedMipFormat::bgra8_srgb ? MTLPixelFormatBGRA8Unorm_sRGB :
            bgra ? MTLPixelFormatBGRA8Unorm :
            layout.format == IndexedMipFormat::bc1_unorm ? MTLPixelFormatBC1_RGBA :
            bc1 ? MTLPixelFormatBC1_RGBA_sRGB :
            layout.format == IndexedMipFormat::bc6h_ufloat ? MTLPixelFormatBC6H_RGBUfloat :
            layout.format == IndexedMipFormat::bc3_srgb ? MTLPixelFormatBC3_RGBA_sRGB :
            layout.format == IndexedMipFormat::bc5_unorm ? MTLPixelFormatBC5_RGUnorm :
                                                           MTLPixelFormatBC7_RGBAUnorm_sRGB;
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
            width:layout.width height:layout.height mipmapped:(layout.levels>1)];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        auto texture = [device newTextureWithDescriptor:desc];
        if (!texture || texture.mipmapLevelCount != layout.levels) fail("indexed_mip_allocation");
        for (Word i=0; i<layout.levels; ++i) {
            const auto data = indexed_mip_level(layout,raw,i);
            const Word width = std::max(1u,layout.width >> i), height = std::max(1u,layout.height >> i);
            const size_t row = bgra ? width*4 : ((width+3)/4)*(bc1 ? 8 : 16);
            [texture replaceRegion:MTLRegionMake2D(0,0,width,height)
                      mipmapLevel:i withBytes:data.data() bytesPerRow:row];
        }
        mipmapped = layout.levels>1;
        return texture;
    }
    if (indexed_small_texture_control(d[3])) {
        const auto a = indexed_small_texture(d,memory);
        return sampled(MTLPixelFormatR8Unorm,a.width,a.height,1,a.width,a.linear.size(),a.linear);
    }
    if (d[3]==0xd1800204 && ((d[1]>>20)&511)==7) {
        const auto view = indexed_z16(d);
        const auto data = view.linear(resource_range(view.address,view.bytes,memory));
        return sampled(MTLPixelFormatR16Unorm,view.width,view.height,1,view.width*2,data.size(),data);
    }
    if (indexed_unorm_array_control(d[3])) {
        const auto a = indexed_unorm_array(d,memory);
        const auto format = a.texel_bytes == 4 ? MTLPixelFormatBGRA8Unorm :
            a.texel_bytes == 1 ? MTLPixelFormatR8Unorm :
            a.rg ? MTLPixelFormatRG8Unorm : MTLPixelFormatR16Unorm;
        const size_t row = size_t(a.width)*a.texel_bytes;
        return sampled(format,a.width,a.height,a.layers,row,row*a.height,a.linear);
    }
    if (d[3] == 0xd0900fac) {
        if (!device.supportsBCTextureCompression) fail("unsupported_indexed_bc7_device");
        const auto bc = indexed_bc7(d,memory);
        const auto row = ((bc.width+3)/4)*16;
        return sampled(MTLPixelFormatBC7_RGBAUnorm,bc.width,bc.height,bc.layers,
                       row,row*((bc.height+3)/4),bc.linear);
    }
    if (d[3] == 0x91b00f2e) {
        const auto bgra = indexed_bgra(d,memory);
        return sampled(bgra.srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm,
                       bgra.width,bgra.height,1,bgra.width*4,bgra.linear.size(),bgra.linear);
    }
    if (indexed_data_control(d[3])) {
        const auto image = indexed_data_image(d);
        const auto data = image.detile(resource_range(image.address,image.bytes,memory));
        const auto format = image.format == IndexedDataFormat::r8_uint ? MTLPixelFormatR8Uint :
            image.format == IndexedDataFormat::r16_unorm ? MTLPixelFormatR16Unorm :
            image.format == IndexedDataFormat::rg8_unorm ? MTLPixelFormatRG8Unorm :
            image.format == IndexedDataFormat::rg16_unorm ? MTLPixelFormatRG16Unorm :
            image.format == IndexedDataFormat::r32_float ? MTLPixelFormatR32Float : MTLPixelFormatBGRA8Unorm;
        return sampled(format,image.width,image.height,1,image.width*image.texel_bytes,data.size(),data);
    }
    const bool small = scoped_small_mip_descriptor(d);
    const bool rect = scoped_rect_mip_descriptor(d);
    mipmapped = small || rect || scoped_mip_descriptor(d);
    if (!mipmapped) return indexed_texture_uma(device,indexed_texture(d,memory));
    const auto bytes = resource_range(Address(d[0]) << 8,
        small ? scoped_small_mip_bytes : rect ? scoped_rect_mip_bytes : scoped_mip_bytes, memory);
    const Word width = small ? 128 : 512, height = rect ? 256 : width;
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB
                                    width:width height:height mipmapped:YES];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    auto texture = [device newTextureWithDescriptor:desc];
    if (!texture) fail("indexed_mip_allocation");
    for (Word i = 0; i < texture.mipmapLevelCount; ++i) {
        const auto data = scoped_mip_level(bytes,i);
        [texture replaceRegion:MTLRegionMake2D(0,0,width >> i,std::max(1u,height >> i))
                  mipmapLevel:i withBytes:data.data() bytesPerRow:4*(width >> i)];
    }
    return texture;
}

// AnyPS5 GuestSamplerResource.cpp, normalized coordinates and weighted averaging.
id<MTLSamplerState> indexed_sampler(id<MTLDevice> device, const std::array<Word,4>& s, bool mipmapped) {
    const Word ratio = s[0] >> 9, filter = (s[2] >> 20) & 3;
    const bool wrap = (s[0]&511) == 0;
    const bool single_level = !mipmapped && s[0] == 0x92 && (s[2] == 0x05000000 || s[2] == 0x05500000);
    if (s[1] != 0xfff000 || s[3] || (!single_level &&
        ((mipmapped ? !wrap : ((s[0]&511) != 0x92 && (s[0]&511) != 0x12)) || ratio > 4 ||
         (s[2] & ~0xf00000u) != 0x06000000 || filter != ((s[2] >> 22) & 3) || !(filter & 1))))
        fail("unsupported_indexed_sampler");
    auto d = [MTLSamplerDescriptor new];
    d.sAddressMode = d.tAddressMode = wrap ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
    d.lodMaxClamp = 4095.f / 256.f;
    d.rAddressMode = (s[0]&0x1c0) ? MTLSamplerAddressModeClampToEdge : MTLSamplerAddressModeRepeat;
    d.minFilter = d.magFilter = filter ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    d.mipFilter = MTLSamplerMipFilterNearest;
    d.maxAnisotropy = filter == 3 ? 1u << ratio : 1;
    return [device newSamplerStateWithDescriptor:d];
}
}

#include "indexed_grid_sampling.inc"
// A proven inactive resource still needs a type-compatible argument
// for Metal. This texture has no guest address or writeback authority.
static id<MTLTexture> inactive_sampled_2d(id<MTLDevice> device, bool array = false) {
    auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:1 height:1 mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    if (array) d.textureType = MTLTextureType2DArray;
    auto texture = [device newTextureWithDescriptor:d];
    if (!texture) fail("inactive_texture_allocation");
    Word zero{};
    [texture replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 slice:0
                 withBytes:&zero bytesPerRow:4 bytesPerImage:4];
    return texture;
}
#include "indexed_compute_artifact.inc"

namespace {
#include "indexed_geometry_uma.inc"

// A sampler can be shared by views with different mip counts. The guest
// selects its filters independently of the number of allocated levels.
id<MTLSamplerState> indexed_graphics_sampler(id<MTLDevice> device, const std::array<Word,4>& words) {
    const auto s = indexed_sampler_state(words);
    auto d = [MTLSamplerDescriptor new];
    d.sAddressMode = d.tAddressMode = s.transparent_border ? MTLSamplerAddressModeClampToBorderColor :
        s.wrap ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
    if (s.transparent_border) d.borderColor = MTLSamplerBorderColorTransparentBlack;
    d.rAddressMode = s.r_wrap ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
    d.lodMaxClamp = 4095.f / 256.f;
    d.minFilter = d.magFilter = s.linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    d.mipFilter = s.mip_linear ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
    d.maxAnisotropy = s.anisotropy;
    if (s.bias != 0) {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
        if (@available(macOS 26.0,*)) d.lodBias = s.bias;
        else fail("unsupported_indexed_lod_bias");
#else
        fail("unsupported_indexed_lod_bias");
#endif
    }
    return [device newSamplerStateWithDescriptor:d];
}

// Sampled resources are immutable within one encoder. Never share views
// across a compute boundary or publications to the guest.
using IndexedTextureCache = std::map<std::array<Word,8>,id<MTLTexture>>;

void bind_indexed_descriptors(id<MTLDevice> device, id<MTLRenderCommandEncoder> encoder,
                         const IndexedStage& stage, std::span<const Snapshot> memory, bool vertex,
                         IndexedTextureCache& cache) {
    if (stage.resources.images.size() != stage.texture_slots.size() ||
        stage.resources.samplers.size() > indexed_sampler_limit)
        fail("indexed_resource_count");
    if (!stage.resources.eud.empty()) {
        if (vertex) [encoder setVertexBytes:stage.resources.eud.data() length:stage.resources.eud.size_bytes()
                          atIndex:stage.flattened_index];
        else [encoder setFragmentBytes:stage.resources.eud.data() length:stage.resources.eud.size_bytes()
                        atIndex:stage.flattened_index];
    }
    std::vector<id<MTLTexture>> textures;
    std::vector<id<MTLSamplerState>> samplers;
    std::array<bool,indexed_sampler_limit> used{};
    for (size_t i=0; i<stage.resources.images.size(); ++i) {
        bool mipmapped = false;
        if (!stage.input.image_active.empty() && !stage.input.image_active[i]) {
            textures.push_back(inactive_sampled_2d(device,stage.array_textures[i]));
            continue;
        }
        const auto& d = stage.resources.images[i];
        auto& texture = cache[d];
        if (!texture) texture = indexed_sampled_uma(device,d,memory,mipmapped);
        if (!texture || (texture.pixelFormat == MTLPixelFormatR8Uint) != stage.unsigned_textures[i] ||
            (texture.textureType == MTLTextureType2DArray) != indexed_array_view(d[3]))
            fail("indexed_texture_shape");
        textures.push_back(texture);
        for (size_t j=0; j<stage.resources.samplers.size(); ++j) {
            if (!(stage.sampler_masks[i] & (uint64_t{1} << j))) continue;
            used[j] = true;
        }
    }
    for (size_t j=0; j<stage.resources.samplers.size(); ++j) {
        const bool active = stage.input.sampler_active.empty() || stage.input.sampler_active[j];
        if (active != used[j]) fail("indexed_unused_sampler");
        auto sampler = active ? indexed_graphics_sampler(device,stage.resources.samplers[j]) :
            [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        if (!sampler) fail("indexed_sampler_allocation");
        samplers.push_back(sampler);
    }
    for (size_t i=0; i<textures.size(); ++i) {
        if (vertex) [encoder setVertexTexture:textures[i] atIndex:stage.texture_slots[i]];
        else [encoder setFragmentTexture:textures[i] atIndex:stage.texture_slots[i]];
    }
    for (size_t i=0; i<samplers.size(); ++i) {
        if (vertex) [encoder setVertexSamplerState:samplers[i] atIndex:stage.sampler_base+i];
        else [encoder setFragmentSamplerState:samplers[i] atIndex:stage.sampler_base+i];
    }
}

IndexedPassResult render_indexed_batch(const SubmissionCapture& capture, std::span<const uint8_t> original,
        std::span<const IndexedBatchItem> items, std::span<const Snapshot> current, const char* path,
        bool single_pair, IndexedPresentation* display = nullptr) {
    @autoreleasepool {
        if (items.empty() || !items.front().draw) fail("empty_indexed_pass");
        auto device = MTLCreateSystemDefaultDevice();
        if (!device || !device.hasUnifiedMemory) fail("indexed_uma_required");
        auto hash = digest(original);
        const auto& firstDraw = *items.front().draw;
        const bool query = firstDraw.occlusion_address != 0;
        const bool mesh = !query && indexed_mesh_route(firstDraw);
        MeshAttachments layered;
        std::optional<IndexedSurface> surface, secondary;
        const bool geometry = !query && !mesh && indexed_geometry_route(firstDraw);
        const bool post = !query && !mesh && !geometry && indexed_post_depth_route(firstDraw);
        GeometryAttachments gbuffer;
        if (post) gbuffer.plan.depth = indexed_post_depth_layout(firstDraw);
        if (geometry) gbuffer.plan = indexed_geometry_pass(firstDraw,current,items.front().current_fill,
                                                          items.front().acquired_buffers);
        const bool dual = !query && !mesh && !geometry && indexed_dual_route(firstDraw);
        id<MTLBuffer> counts = nil;
        if (query) {
            if (display || items.size() > device.maxBufferLength / sizeof(uint64_t))
                fail("invalid_indexed_query_batch");
            for (const auto& item : items) {
                if (!item.draw || !item.draw->occlusion_address || item.draw->indices.automatic ||
                    !same_indexed_query_attachment(firstDraw,*item.draw))
                    fail("indexed_attachment_change");
                (void)indexed_query_raster(*item.draw);
            }
            gbuffer.plan.depth = indexed_depth_layout(firstDraw);
            const auto bytes = items.size()*sizeof(uint64_t);
            counts = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            if (!counts || !counts.contents) fail("indexed_query_allocation");
            std::memset(counts.contents,0,bytes);
        } else if (mesh) layered.plan = indexed_mesh_targets(firstDraw,current);
        else {
            if (dual) {
                (void)indexed_dual_targets(firstDraw,current);
                secondary.emplace(indexed_target(firstDraw,current,1));
            }
            surface.emplace(geometry ? gbuffer.color_target(firstDraw,current,0) : indexed_target(firstDraw,current));
            if (dual && (indexed_surfaces_overlap(*surface,*secondary) ||
                         (display && (display->selects(surface->address) || display->selects(secondary->address)))))
                fail("invalid_dual_attachment");
        }
        // Exclude every active color and metadata plane from sampled, buffer
        // and physical reads, including indirect references.
        std::vector<Snapshot> memory(current.begin(),current.end());
        std::erase_if(memory,[&](const Snapshot& r) {
            auto overlaps = [&](Address base,size_t bytes) {
                return bytes && (base < r.address ? r.address-base < bytes : base-r.address < r.data.size());
            };
            // Pixel reads may share immutable expanded depth, never metadata.
            if (post && indexed_post_depth_readable(gbuffer.plan.depth,r)) return false;
            if (query && r.address == gbuffer.plan.depth.depth.address &&
                r.data.size() == gbuffer.plan.depth.depth.bytes) return false;
            if (post && gbuffer.active(overlaps)) return true;
            if (geometry || query) return gbuffer.active(overlaps);
            if (mesh) {
                for (const auto& t : layered.plan.targets)
                    if (overlaps(t.color.address,t.color.bytes) || overlaps(t.keys.address,t.keys.bytes)) return true;
                return false;
            }
            return overlaps(surface->address,surface->bytes) || overlaps(surface->key_address,surface->key_bytes) ||
                   (secondary && (overlaps(secondary->address,secondary->bytes) ||
                                  overlaps(secondary->key_address,secondary->key_bytes)));
        });
        const bool present = !query && !mesh && !geometry && display && display->selects(surface->address);
        if (present && post) fail("invalid_geometry_display");
        auto output = (mesh || query) ? nil : indexed_texture_uma(device,*surface,present);
        auto second = dual ? indexed_texture_uma(device,*secondary) : nil;
        auto queue = [device newCommandQueue];
        auto commands = [queue commandBuffer];
        if (!commands) fail("indexed_pipeline_setup");
        auto encoder = query ? gbuffer.begin_query(device,commands,counts,firstDraw,current) :
            mesh ? layered.begin(device,commands,current) :
            (geometry || post) ? gbuffer.begin(device,commands,output,firstDraw,current,display) :
            begin_compiled_render(commands,output,nil,firstDraw.indices.draw_offset,second);
        struct EndPass {
            id<MTLRenderCommandEncoder> encoder;
            ~EndPass() { [encoder endEncoding]; }
        } pass{encoder};
        DrawUploads uploads;
        IndexedTextureCache texture_cache;
        size_t query_offset = 0;
        for (const auto& item : items) @autoreleasepool {
            if (!item.draw || (!single_pair && !item.segment)) fail("invalid_indexed_item");
            const auto& draw = *item.draw;
            const auto& p = draw.indices;
            if (query != bool(draw.occlusion_address)) fail("indexed_attachment_change");
            if (!query && (mesh != indexed_mesh_route(draw) || (!mesh && geometry != indexed_geometry_route(draw)) ||
                (!mesh && !geometry && dual != indexed_dual_route(draw))))
                fail("indexed_attachment_change");
            if (post != indexed_post_depth_route(draw)) fail("indexed_attachment_change");
            if (dual || geometry || post) {
                if (!same_indexed_attachment(firstDraw,draw)) fail("indexed_attachment_change");
            } else if (!query && !mesh && items.size() > 1 && surface->format == IndexedSurfaceFormat::rg16_float) {
                const auto layout = linear_rg16_target_from_cx([&](Word reg) {
                    return register_value(draw.registers,0xa000+reg);
                });
                if (layout.address != surface->address || layout.width != surface->width ||
                    layout.height != surface->height) fail("indexed_attachment_change");
            } else if (!query && !mesh && items.size() > 1 && surface->key_bytes &&
                       surface->format == IndexedSurfaceFormat::bgra8_unorm) {
                if (!same_indexed_display_attachment(firstDraw,draw)) fail("indexed_attachment_change");
            } else if (!query && !mesh && items.size() > 1) {
                const auto layout = indexed_tiled_bgra_target_from_cx([&](Word reg) {
                    return register_value(draw.registers,0xa000+reg);
                });
                if (layout.color.address != surface->address || layout.color.width != surface->width ||
                    layout.color.height != surface->height || layout.cmask != surface->key_address)
                    fail("indexed_attachment_change");
            }
            const auto dir = single_pair ? std::filesystem::path(path) :
                std::filesystem::path(path) / ("pair"+std::to_string(item.ordinal));
            const auto pair = dir.c_str();
            std::optional<IndexedStreamPosition> position;
            if (item.segment) position = IndexedStreamPosition{item.segment,item.ordinal};
            // The operator supplies a trusted local compiler output directory.
            // Its manifest detects stale or mixed products, not authenticity.
            const auto manifest = json_file((std::filesystem::path(pair) / "manifest.json").c_str());
            if (manifest.count != 8) fail("invalid_indexed_manifest");
            auto vs = load_indexed_stage(device,hash,capture,draw,memory,pair,manifest,mesh ? CompiledStage::mesh : CompiledStage::vertex,position);
            auto ps = load_indexed_stage(device,hash,capture,draw,memory,pair,manifest,CompiledStage::fragment,position);
            IndexedStreams fetch{};
            if (mesh) {
                const auto base = register_value(draw.registers,0xc24a);
                if (!base || !generic_draw_range(p.count,*base)) fail("invalid_mesh_draw");
                fetch.minimum = *base;
                fetch.maximum = *base+p.count-1;
                if (!p.automatic) {
                    const auto raw = resource_range(p.address,p.bytes,memory);
                    const auto indices = effective_indices(raw,p.width,*base);
                    const auto bounds = std::minmax_element(indices.begin(),indices.end());
                    fetch.minimum = *bounds.first;
                    fetch.maximum = *bounds.second;
                }
            } else fetch = indexed_streams(capture,draw,vs.input.module,memory);
            for (const auto* input : {&vs.input,&ps.input})
                if (input->first_vertex != fetch.minimum || input->vertex_count != fetch.maximum)
                    fail("indexed_vertex_bounds_mismatch");
            if (fetch.streams.size() > 16)
                fail("indexed_resource_count");
            std::optional<std::array<IndexedRaster,2>> pair_state;
            if (dual) pair_state = indexed_dual_raster(draw,indexed_dual_targets(draw,current));
            std::optional<IndexedMrtRaster> mrt;
            if (query) mrt = indexed_query_raster(draw);
            else if (geometry) mrt = indexed_mrt_raster(draw,gbuffer.plan.colors);
            const auto state = mrt ? IndexedRaster{mrt->raster,query ? 0u : 15u,mrt->cull_back,mrt->front_clockwise} :
                mesh ? indexed_mesh_raster(draw,layered.plan.width,layered.plan.height) :
                post ? indexed_post_depth_raster(draw,surface->width,surface->height) :
                dual ? pair_state->front() : indexed_raster(draw,surface->width,surface->height);
            IndexedMeshDispatch grid{};
            DrawUpload index{};
            if (mesh) {
                grid = layered.bind(device,encoder,draw,vs,ps,current);
            } else {
                auto desc = [MTLRenderPipelineDescriptor new];
                desc.vertexFunction = vs.function;
                desc.fragmentFunction = ps.function;
                if (!query) desc.colorAttachments[0].pixelFormat = output.pixelFormat;
                if (geometry || query || post) gbuffer.bind(device,encoder,desc,draw);
                if (!geometry && !query && state.write_mask) configure_blend(desc.colorAttachments[0], *state.raster.blend_equations);
                if (dual) {
                    desc.colorAttachments[1].pixelFormat = second.pixelFormat;
                    configure_blend(desc.colorAttachments[1], *pair_state->back().raster.blend_equations);
                }
                if (post && !state.write_mask)
                    desc.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
                else if (state.write_mask == 1)
                    desc.colorAttachments[0].writeMask = MTLColorWriteMaskRed;
                else if (state.write_mask == 3)
                    desc.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen;
                else if (state.write_mask == 12)
                    desc.colorAttachments[0].writeMask = MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha;
                else if (state.write_mask == 7)
                    desc.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskBlue;
                auto layout = [MTLVertexDescriptor vertexDescriptor];
                std::vector<DrawUpload> streams;
                // Keep the former stream slots for small layouts. An extended
                // vertex stage may also consume storage and a flat user table.
                const size_t first = std::max<size_t>(9,vs.bindings.storage_base +
                    vs.bindings.buffer_count + !vs.resources.eud.empty());
                if (first > 25 || fetch.streams.size() > 25-first) fail("indexed_vertex_slot_collision");
                for (const auto& stream : fetch.streams) {
                    const size_t slot = first + streams.size();
                    auto attr = layout.attributes[stream.location];
                    attr.bufferIndex = slot;
                    switch (stream.format) {
                    case 20: attr.format = MTLVertexFormatUInt; break;
                    case 27: attr.format = MTLVertexFormatUShort2; break;
                    case 29: attr.format = MTLVertexFormatHalf2; break;
                    case 56: attr.format = MTLVertexFormatUChar4Normalized; break;
                    case 57: attr.format = MTLVertexFormatChar4Normalized; break;
                    case 60: attr.format = MTLVertexFormatUChar4; break;
                    case 64: attr.format = MTLVertexFormatFloat2; break;
                    case 74: attr.format = MTLVertexFormatFloat3; break;
                    case 77: attr.format = MTLVertexFormatFloat4; break;
                    default: fail("indexed_stream_format");
                    }
                    layout.layouts[slot].stride = stream.stride;
                    layout.layouts[slot].stepRate = stream.zero_fetch ? 0 : 1;
                    layout.layouts[slot].stepFunction = stream.zero_fetch ? MTLVertexStepFunctionConstant :
                        stream.instance ?
                        MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
                    if (stream.tail) {
                        const auto size = stream.bytes.size() + stream.tail;
                        auto padded = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
                        if (!padded) fail("indexed_vertex_allocation");
                        stream.write_padded({static_cast<uint8_t*>(padded.contents),size});
                        streams.push_back({padded,0});
                    } else streams.push_back(uploads.copy(device,stream.bytes,stream.prefix));
                    if (!streams.back().buffer) fail("indexed_vertex_allocation");
                }
                desc.vertexDescriptor = layout;
                NSError* error = nil;
                auto pipeline = native_metal::pipeline(device,desc,nullptr,&error);
                if (!p.automatic) index = uploads.copy(device,fetch.indices,0);
                if (!pipeline || (!p.automatic && !index.buffer)) fail("indexed_pipeline_setup");
                [encoder setRenderPipelineState:pipeline];
                if (!vs.sampled_only && (!vs.input.module.push_constants.empty() || !vs.input.module.bindings.empty()))
                    bind_stage(device,encoder,vs.bindings,true,p.draw_offset,&uploads);
                for (size_t i=0; i<streams.size(); ++i)
                    [encoder setVertexBuffer:streams[i].buffer offset:streams[i].offset atIndex:first+i];
            }
            if (!ps.sampled_only && (!ps.input.module.push_constants.empty() || !ps.input.module.bindings.empty()))
                bind_stage(device,encoder,ps.bindings,false,p.draw_offset,&uploads);
            if (!mesh) bind_indexed_descriptors(device,encoder,vs,memory,true,texture_cache);
            bind_indexed_descriptors(device,encoder,ps,memory,false,texture_cache);
            const auto& r = state.raster;
            [encoder setViewport:MTLViewport{r.x,r.y,r.width,r.height,0,1}];
            [encoder setScissorRect:MTLScissorRect{r.left,r.top,r.scissor_width,r.scissor_height}];
            [encoder setFrontFacingWinding:state.front_clockwise ? MTLWindingClockwise : MTLWindingCounterClockwise];
            [encoder setCullMode:mrt && mrt->cull_front ? MTLCullModeFront : state.cull_back ? MTLCullModeBack : MTLCullModeNone];
            if (mesh) {
                const auto& g = grid.groups;
                const auto& l = grid.local;
                [encoder drawMeshThreadgroups:MTLSizeMake(g[0],g[1],g[2])
                    threadsPerObjectThreadgroup:MTLSizeMake(1,1,1)
                    threadsPerMeshThreadgroup:MTLSizeMake(l[0],l[1],l[2])];
            } else if (p.automatic) {
                const auto type = r.topology == PrimitiveTopology::triangle_strip ?
                    MTLPrimitiveTypeTriangleStrip : MTLPrimitiveTypeTriangle;
                [encoder drawPrimitives:type vertexStart:fetch.base vertexCount:p.count
                    instanceCount:p.instances baseInstance:0];
            } else {
                if (query)
                    [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:query_offset];
                [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:p.count
                    indexType:(p.width == 2 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32)
                    indexBuffer:index.buffer indexBufferOffset:index.offset instanceCount:p.instances baseVertex:fetch.base baseInstance:0];
                if (query) {
                    [encoder setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
                    query_offset += sizeof(uint64_t);
                }
            }
        }
        [encoder endEncoding];
        pass.encoder = nil;
        if ((geometry || post) && (gbuffer.plan.depth.write_depth || gbuffer.plan.depth.write_stencil))
            gbuffer.depth.resolve(device,commands);
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) fail("indexed_draw_failed");
        if (query) {
            if (query_offset != items.size()*sizeof(uint64_t)) fail("incomplete_indexed_queries");
            IndexedPassResult result;
            result.occlusion.reserve(items.size());
            const auto* samples = static_cast<const uint64_t*>(counts.contents);
            for (size_t i=0; i<items.size(); ++i)
                result.occlusion.emplace_back(items[i].draw->occlusion_address,samples[i]);
            return result;
        }
        if (mesh) return layered.finish(current);
        const auto& target = *surface;
        std::vector<uint8_t> pixels(target.linear.size());
        const size_t stride = target.pixel_bytes();
        [output getBytes:pixels.data() bytesPerRow:target.width*stride
              fromRegion:MTLRegionMake2D(0,0,target.width,target.height) mipmapLevel:0];
        size_t changed = 0;
        for (size_t i=0; i<pixels.size(); i+=stride)
            changed += std::memcmp(pixels.data()+i,target.linear.data()+i,stride) != 0;
        // Distinguish an alpha-only change or clear from varied RGB.
        std::set<std::array<uint64_t,2>> colors;
        const uint64_t mask = target.format == IndexedSurfaceFormat::r8_unorm ? UINT8_MAX :
            target.format == IndexedSurfaceFormat::rgba32_float ? UINT64_MAX :
            target.format == IndexedSurfaceFormat::rgba16_float ? 0xffffffffffffull :
            (target.format == IndexedSurfaceFormat::rg16_unorm ||
             target.format == IndexedSurfaceFormat::rg16_float ||
             target.format == IndexedSurfaceFormat::rg11b10_float) ? UINT32_MAX :
            (target.format == IndexedSurfaceFormat::bgra8_unorm ||
             target.format == IndexedSurfaceFormat::bgra8_srgb) ? 0xffffff : 0x3fffffff;
        for (size_t i=0; i<pixels.size() && colors.size()<256; i+=stride) {
            std::array<uint64_t,2> value{};
            std::memcpy(value.data(),pixels.data()+i,stride);
            colors.insert({value[0] & mask,value[1] & UINT32_MAX});
        }
        if (post && register_value(firstDraw.registers,0xa08e) == 0) {
            if (changed) fail("unexpected_stencil_color_write");
            std::vector<Resource> db;
            gbuffer.finish(current,db);
            return {std::move(db),0,0};
        }
        auto writes = indexed_writeback(target,pixels);
        // Both color planes and their DCC keys stay local until the queue
        // validates every output. Only the primary contributes RGB stats.
        if (dual) {
            std::vector<uint8_t> other(secondary->linear.size());
            [second getBytes:other.data() bytesPerRow:secondary->width*secondary->pixel_bytes()
                  fromRegion:MTLRegionMake2D(0,0,secondary->width,secondary->height) mipmapLevel:0];
            for (auto& plane : indexed_writeback(*secondary,other)) writes.push_back(std::move(plane));
        }
        if (geometry || post) gbuffer.finish(current,writes);
        if (present) retain_indexed_texture(*display,target.address,output);
        return {std::move(writes),changed,colors.size()};
    }
}
}

IndexedPassResult replay_indexed_batch(const SubmissionCapture& capture, std::span<const uint8_t> identity,
        std::span<const IndexedBatchItem> items, std::span<const Snapshot> memory, const char* pack,
        IndexedPresentation* display) {
    return render_indexed_batch(capture,identity,items,memory,pack,false,display);
}

IndexedPassResult replay_indexed_draw(const SubmissionCapture& capture, std::span<const uint8_t> original,
                                     const IndexedDrawStep& draw, std::span<const Snapshot> memory,
                                     const char* pair, std::optional<IndexedStreamPosition> position) {
    const IndexedBatchItem item{&draw,position ? position->segment : 0,position ? position->ordinal : 0};
    return render_indexed_batch(capture,original,{&item,1},memory,pair,true);
}
}
