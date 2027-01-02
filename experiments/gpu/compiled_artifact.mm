#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <CommonCrypto/CommonDigest.h>

#include "compiled_artifact.hpp"
#include "realtime_shader_key.hpp"
#include "../live/uma_transaction.hpp"
#include "indexed_batch.hpp"
#include "indexed_array_texture.hpp"
#include "indexed_pair_metal.hpp"
#include "host_timing.hpp"
#include "realtime_surface_write.hpp"
#include "realtime_light_mask.hpp"
#include "realtime_pipeline_archive.hpp"
#include "realtime_tiled_readback.hpp"
#include "resident_texture.hpp"
#include "shared_linear.hpp"
#include "realtime_upload.hpp"
#include "realtime_zero.hpp"
#include "gpu/completion_label.hpp"
#include "gpu/tiled.hpp"
#include "gpu/video_slots.hpp"
#include "gpu/guest_surface_write.hpp"
#include "gpu/metal/metal_blend.hpp"
#include "gpu/metal/compiled_sampling.hpp"
#include "gpu/metal/tiled_formats.hpp"
#include "gpu/primitive_views.hpp"
#include "gpu/storage_guard.hpp"
#include "gpu/first_draw_inputs.hpp"
#include "gpu/metal/ordered_frame.hpp"
#include "gpu/metal/ordered_passes.hpp"
#include "gpu/metal/observed_batch.hpp"
#include "indexed_bindings.hpp"
#include "scoped_mip.hpp"

#include <iostream>

#include <bit>
#include <charconv>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <tuple>

namespace ps5::live {
const cpu::GpuLease& flip_lease(const UmaTransaction& t) { return t.lease; }
void commit_flip(UmaTransaction& t) noexcept { t.commit(); }
}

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
    if (!std::filesystem::is_regular_file(path)) fail("compiled_artifact_unavailable");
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

StageInput stage(NSString* capture_hash, CompiledStage expected, const char* spv,
                 const char* json, NSString* reflection_hash = nil,
                 std::optional<Word> guarded_storage_element = std::nullopt,
                 NSDictionary* indexed = nil, const IndexedPairRequest* request = nullptr) {
    const auto metadata = read(json);
    if (reflection_hash && ![digest(metadata) isEqual:reflection_hash])
        fail(indexed ? "indexed_pair_artifact_mismatch" : "compiled_storage_proof_reflection_mismatch");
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
    if (indexed) {
        if (expected == CompiledStage::fragment) {
            const auto exports = object(fields[@"color_exports"]);
            if (!request || word(exports[@"target_mask"]) != request->target_mask ||
                word(exports[@"shader_mask"]) != request->shader_mask ||
                word(exports[@"export_formats"]) != request->export_formats)
                fail("indexed_pair_color_mismatch");
        }
        if (indexed.count != draw.count) fail("indexed_pair_draw_mismatch");
        for (NSString* key in indexed)
            if (integer(draw[key],UINT64_MAX) != [indexed[key] unsignedLongLongValue])
                fail("indexed_pair_draw_mismatch");
        input.first_vertex = word(draw[@"base_vertex"]);
        input.vertex_count = word(draw[@"index_count"]);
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
    if (id raw = fields[@"indexed_sampler_sites"]) {
        if (!indexed || !reflection_hash || expected!=CompiledStage::fragment)
            fail("invalid_indexed_literal_sampler");
        const auto sites=words(raw);
        if (sites.size()!=5) fail("invalid_indexed_literal_sampler");
        std::ranges::copy(sites,module.indexed_sampler_sites.emplace().begin());
    }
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
                              flags(b[@"buffer_written"]), flags(b[@"buffer_atomic"]), {}, std::nullopt};
        if (id shape = b[@"image_shape"]) entry.image_shape = word(shape);
        if (id samplers = b[@"image_samplers"])
            for (id mask in array(samplers, 64)) entry.image_samplers.push_back(integer(mask, UINT64_MAX));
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
    if (guarded_storage_element) {
        const size_t push_index = size_t(module.memory_offset_dword) * sizeof(Word) + *guarded_storage_element;
        if (module.runtime_abi != 14 || module.push_offset || !fields[@"memory_offset_dword"] ||
            push_index >= module.push_constants.size() || module.push_constants[push_index] != 0)
            fail("compiled_storage_proof_push_offset_mismatch");
    }
    return input;
}
template<size_t Count> struct StageStorage {
    std::array<uint8_t,128> push{};
    std::array<Word,Count+1> sizes{};
    std::array<std::span<const uint8_t>,Count> buffers;
    size_t buffer_count{};
    std::span<const Word> shader_data;
    Word storage_base = 1;
};

using StageResources = StageStorage<2>;

StageResources stage_resources(const CompiledModule& module, const CompiledBinding& storage,
                               std::span<const Snapshot> snapshots, const FillBatch* fills,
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
        for (size_t slot = 0; fills && slot < fills->destinations(); ++slot)
            if (fill_overlaps(fills->extent(slot), address, extent))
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

void bind_stage(id<MTLDevice> device, id<MTLRenderCommandEncoder> encoder,
                const auto& resources, bool vertex, std::size_t offset, DrawUploads* uploads) {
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
        [encoder setFragmentBuffer:data.buffer offset:data.offset atIndex:1];
    }
    bytes(resources.sizes, 25);
    for (size_t i = 0; i < resources.buffer_count; ++i) {
        const auto payload = resources.buffers[i];
        const auto [buffer, buffer_offset] = upload(payload);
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
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLTexture> zero_texture = metal::compiled_null_texture(device);
    FillRenderer fills;
    DrawUploads uploads;
    id<MTLBuffer> initial_upload;
    ReplayCache(bool optimize, ColorWritePolicy policy) : optimized(optimize), color_writes(policy) {
        archive.configure(device, std::getenv("PS5_RT_PIPELINE_ARCHIVE"),
                          std::getenv("PS5_RT_CAPTURE_PIPELINES"));
    }
    const bool optimized;
    const ColorWritePolicy color_writes;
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
    ::ps5::live::SharedBufferRegistry registry{device};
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

void check_realtime_abi(const CompiledDraw& compiled, const CommandEvent& draw) {
    const auto reject = [&](const char* reason) { return Error{reason, draw.offset, 0, 0, "renderer"}; };
    if (compiled.vertex.stage != CompiledStage::vertex || compiled.fragment.stage != CompiledStage::fragment)
        throw reject("invalid_compiled_stage_entry");
    if (compiled.vertex.physical_addresses || compiled.fragment.physical_addresses ||
        compiled.vertex.physical_address_abi || compiled.fragment.physical_address_abi)
        throw reject("unsupported_metal_physical_address_abi");
    if (compiled.vertex.runtime_abi != 14 || compiled.fragment.runtime_abi != 14)
        throw reject("unsupported_metal_compiled_runtime_abi");
    if (!compiled.vertex.specialization.empty() || !compiled.fragment.specialization.empty())
        throw reject("unsupported_metal_compiled_specialization");
    if (compiled.vertex.bindings.size() != 1)
        throw reject("unsupported_metal_compiled_binding_layout");
}

BufferView checked_vertex_layout(const CompiledDraw& compiled, const CommandEvent& draw,
                                 const PrimitiveViews& views, std::span<const Snapshot> snapshots) {
    const auto reject = [&](const char* reason) { return Error{reason, draw.offset, 0, 0, "renderer"}; };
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
    return vertices;
}

PreparedPipeline prepare_pipeline(id<MTLDevice> device, const CompiledDraw& compiled, const CommandEvent& draw,
                                  Word reset_state, TiledSurface target, const PrimitiveViews& views,
                                  std::span<const Snapshot> snapshots, std::span<const uint8_t> lib,
                                  bool after_suspend = false, ReplayCache* cache = nullptr,
                                  const ReplayCache::LibraryBytes& stable_library = {},
                                  const OrderedReplayCompletion* completion = nullptr, size_t ordinal = 0,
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
    const auto vertices = checked_vertex_layout(compiled, draw, views, snapshots);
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
    for (const auto& attr : compiled.vertex.vertex_attributes) {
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
        [library newFunctionWithName:@"vertex_main"];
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
        [fragment_library newFunctionWithName:@"fragment_main"];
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
    const auto start = ReplayClock::now();
    auto pipeline = program ? cache->archive.create(device, descriptor, &error) :
        [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (completion)
        std::fprintf(stderr, "RT_SHADER_PIPELINE %u draw=%zu us=%" PRIu64 " ok=%d\n",
                     completion->sequence, ordinal, elapsed_us(start), pipeline != nil);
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
    const cpu::GpuLease* lease{};
    id<MTLTexture> binding{};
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
        } else if (image[3] == 0xd0000facu && (linear_images || writes)) {
            const auto image_layout = linear_image_layout(image, draw.offset);
            // Cache admission has the descriptor. Replay also requires live backing.
            if (!linear_images) continue;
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

// The sidecar proves the original packet only. Re-establish the guard,
// direct descriptor and exact host extent for the current packet. The
// subsequent resource lookup also checks read-only flags and live bytes.
StorageProof live_storage_proof(const CompiledModule& module, const CommandEvent& packet,
                                OrderedStorageRange range, auto verify_guard) {
    const auto [element, bytes] = range;
    const auto& ssbo = binding(module, CompiledBindingKind::storage_buffer,
                               CompiledBindingRole::guest_buffers, 65, packet.offset);
    if (element >= ssbo.count || ssbo.count > 2 || ssbo.guest_descriptor.size() != ssbo.count * 4ull ||
        ssbo.buffer_read_bound.size() != ssbo.count || ssbo.buffer_read_bound[element] ||
        !bytes || Address(ssbo.guest_descriptor[element * 4 + 2]) * 16 != bytes || !verify_guard(element))
        throw Error{"compiled_storage_proof_binding_mismatch", packet.offset, 0, 0, "renderer"};
    const auto* d = ssbo.guest_descriptor.data() + element * 4;
    if (!live_descriptor(packet, std::array<Word, 4>{d[0], d[1], d[2], 0x4dfac}))
        throw Error{"compiled_storage_proof_descriptor_mismatch", packet.offset, 0, 0, "renderer"};
    return {Word(packet.offset), element, bytes, nil, nil};
}

StageResources ordered_fragment_resources(const CompiledModule& fragment, const CommandEvent& draw,
                                          std::span<const Snapshot> snapshots, const FillBatch* fills,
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
        for (size_t slot = 0; fills && slot < fills->destinations(); ++slot)
            if (fill_overlaps(fills->extent(slot), guest.address(), size))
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

void encode_draw(id<MTLDevice> device, id<MTLRenderCommandEncoder> encoder, const CommandEvent& draw,
                 const PreparedPipeline& prepared, const StageResources& vertex_resources,
                 const StageResources& fragment_resources,
                 std::span<const id<MTLTexture>> sampled_textures, CompiledSampler sampling,
                 id<MTLBuffer> visibility = nil, ReplayCache* cache = nullptr,
                 DrawUploads* uploads = nullptr,
                 id<MTLRenderPipelineState> coverage = nil) {
    const auto reject = [&](const char* reason) {
        return Error{reason, draw.offset, 0, 0, "renderer"};
    };
    const auto& [pipeline, vertices, raster] = prepared;
    auto sampler = cache ? cache->sampler(sampling) : metal::compiled_sampler(device, sampling);
    const size_t vertex_prefix = size_t(raster.first_vertex) * vertices.stride;
    if (vertex_prefix > 16u * 1024 * 1024 || vertices.bytes.size() > 16u * 1024 * 1024 - vertex_prefix)
        throw reject("compiled_vertex_upload_budget");
    const auto [vertex_data, vertex_offset] = uploads ?
        uploads->copy(device, vertices.bytes, vertex_prefix) :
        DrawUploads::standalone(device, vertices.bytes, vertex_prefix);
    if (!sampler || !vertex_data) throw reject("compiled_metal_draw_resources");
    const auto topology = metal::bind_raster(encoder, pipeline, raster, visibility);
    [encoder setVertexBuffer:vertex_data offset:vertex_offset atIndex:3];
    bind_stage(device, encoder, vertex_resources, true, draw.offset, uploads);
    bind_stage(device, encoder, fragment_resources, false, draw.offset, uploads);
    for (NSUInteger slot = 0; slot < sampled_textures.size(); ++slot)
        [encoder setFragmentTexture:sampled_textures[slot] atIndex:slot];
    [encoder setFragmentSamplerState:sampler atIndex:0];
    if (coverage) {
        [encoder setRenderPipelineState:coverage];
        [encoder drawPrimitives:topology vertexStart:raster.first_vertex vertexCount:raster.vertex_count];
        [encoder setRenderPipelineState:pipeline];
    }
    [encoder drawPrimitives:topology vertexStart:raster.first_vertex vertexCount:raster.vertex_count];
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
            snapshots, &fills, {views.viewport_buffer(), views.dimensions_buffer()}, draw.offset);
        const auto fragment_resources = stage_resources(compiled.fragment,
            binding(compiled.fragment, CompiledBindingKind::storage_buffer, CompiledBindingRole::guest_buffers, 65, draw.offset),
            snapshots, &fills, {parameter_buffer(draw), phase_buffer(draw)}, draw.offset);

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
        metal::ColorStreams streams;
        metal::OrderedPasses passes(commands, streams);
        auto render = passes.begin(target_texture, false, {}, visibility);
        if (!render) throw reject("compiled_metal_render_encoder");
        encode_draw(device, render, draw, prepared, vertex_resources, fragment_resources,
                    std::span{&sampled_texture, 1}, sampling.sampler, visibility);
        passes.close();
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
    const bool legacy = word(record[@"version"]) == 1;
    const auto slots = array(record[@"slot_addresses"], video_slot_count);
    const Word start = legacy ? 0 : word(record[@"slot_start"]);
    if ((legacy && (slots.count != 2 || record[@"slot_start"])) ||
        !valid_video_range(start, slots.count) || registration.slot < start ||
        registration.slot - start >= slots.count)
        fail("ordered_registration_receipt_slot_mismatch");
    constexpr Address max_address = (Address{1} << 48) - 1;
    std::array<Address, video_slot_count> addresses{};
    for (size_t i = 0; i < slots.count; ++i) {
        const auto base = addresses[i] = integer(slots[i], max_address);
        if (!base || (i == registration.slot - start && base != registration.address))
            fail("ordered_registration_receipt_slot_mismatch");
        const auto surface = rgba_tiles(base, registration.width, registration.height);
        for (size_t j = 0; j < i; ++j) {
            if (addresses[j] == base) fail("ordered_registration_receipt_slot_mismatch");
            const auto [low, high] = std::minmax(base, addresses[j]);
            if (high - low < surface.size) fail("ordered_registration_receipt_slot_overlap");
        }
    }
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
        // Only the realtime importer requests range metadata.
        if (range_independent) {
            for (NSString* field in @[@"translation_key", @"entry_point", @"translated_spirv_path",
                                      @"translated_spirv_sha256"]) {
                if ((packed[field] || variant[field]) && ![packed[field] isEqual:variant[field]])
                    fail("ordered_pack_stage_identity_mismatch");
            }
            if ((variant[@"artifact_path"] || variant[@"artifact_sha256"]) &&
                (![variant[@"artifact_path"] isEqual:translation[@"artifact_path"]] ||
                 ![variant[@"artifact_sha256"] isEqual:translation[@"artifact_sha256"]]))
                fail("ordered_pack_library_hash_mismatch");
        }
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
        const auto label = completion_label(event, capture.commands);
        if (!label) continue;
        const auto [count, value] = *label;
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
            case TiledPixelFormat::rg16_float: entry[@"format"] = @"rg16_float"; break;
            case TiledPixelFormat::rgba16_float: entry[@"format"] = @"rgba16_float"; break;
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
    OrderedReadback(ReplayCache& cache, const OrderedFrameReplay& plan,
                    id<MTLCommandBuffer> commands, Address resident) {
        size_t bytes = 0;
        for (const auto& [address, surface] : plan.textures) {
            if (address == resident) continue;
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

// Plan before creating pipelines because coverage must run on the producer,
// while the consumer establishes the zero-input behavior.
std::vector<LightAction> plan_legacy_lighting(const OrderedFrameReplay& plan,
                                              std::span<const OrderedArtifact> artifacts,
                                              std::span<const Snapshot> snapshots, bool after_suspend) {
    std::vector<LightAction> actions(plan.draws.size(), LightAction::normal);
    const auto transparent = [&](SurfaceState state) {
        for (size_t j = 0; j < plan.fills.dispatches(); ++j) {
            const auto step = plan.fills.step(j);
            if (step.offset == state.offset && step.extent.address == state.address)
                return step.expected == decltype(step.expected){};
        }
        return false;
    };
    const auto window = plan.reset_state == 0 || after_suspend ? WindowOffset::verified_reset_zero
                                                                : WindowOffset::unknown;
    const auto geometry = [&](size_t index, LightCoverage required) {
        const auto& item = plan.draws[index];
        return verify_light_geometry(required, item.packet, item.target, window,
                                     artifacts[index].modules().vertex.guest_entry, snapshots);
    };
    std::vector<LightMaskPass> passes;
    for (size_t i = 0; i < plan.draws.size(); ++i) {
        const auto& item = plan.draws[i];
        const auto& sample = item.sampled[0];
        const auto& draw = item.packet;
        const auto& compiled = artifacts[i].modules();
        if (!sample || !item.versions.sampled[0] || sample->format != TiledPixelFormat::rgba8_unorm ||
            item.target.format != sample->format ||
            item.target.width != sample->width || item.target.height != sample->height ||
            !is_light_pass(draw.require(0xa08e) & draw.require(0xa08f), draw.require(0xa1e0),
                           compiled.fragment.guest_entry, snapshots) ||
            !geometry(i, LightCoverage::full)) continue;
        const auto& image = binding(compiled.fragment, CompiledBindingKind::sampled_image,
                                    CompiledBindingRole::guest_images, 68, draw.offset);
        if (image.count != 1) continue;
        while (passes.size() < i) {
            const auto index = passes.size();
            const auto& producer = plan.draws[index];
            const auto& packet = producer.packet;
            passes.push_back({producer.target, producer.versions.before, producer.versions.after,
                packet.require(0xa08e), packet.require(0xa08f), packet.require(0xa1e0),
                artifacts[index].modules().fragment.guest_entry,
                producer.versions.sampled[0]});
        }
        size_t assembly{};
        const auto action = light_action(passes, *item.versions.sampled[0], snapshots, transparent, geometry, &assembly);
        if (action == LightAction::cover_tiles) actions[assembly] = action;
        else actions[i] = action;
    }
    return actions;
}

// Account only successful completion transfers. Publication is a separate
// consumer, so a leased buffer incurs no host copy here, even when the guest
// will subsequently receive a copy. The blit and swizzle are distinct passes.
void trace_metal_transfers(const OrderedReplayCompletion& result, const OrderedFrameReplay& plan,
                           bool gpu_flip, bool leased_clears, uint64_t tile_begin, uint64_t tile_end,
                           uint64_t fill_copy_ns) {
    for (const auto& resource : result.resources) {
        const bool draw = resource.writer.writer == SurfaceWriter::draw;
        const bool flip = resource.address == result.surface.address;
        const bool gpu_tile = draw && flip && gpu_flip;
        const char* tile_path = result.direct_flip ? "direct_tile" : "gpu_tile";
        const bool lease = leased_clears && resource.writer.writer == SurfaceWriter::clear;
        const auto surface = draw ? plan.textures.at(resource.address) : TiledSurface{};
        const size_t extent = resource.resident ? surface.size : resource.bytes.size();
        const size_t blit = resource.resident ? 0 : size_t(surface.row_bytes()) * surface.height;
        size_t host = lease || resource.resident ? 0 : extent;
        if (draw && !resource.resident) {
            // tile_rows pre-copies each partial 64 KiB tile in full before
            // overwriting its active pixels. Complete tiles need no pre-copy.
            const auto tile_height = surface.pixel_bytes() == 8 ? 64u : 128u;
            const size_t full_tiles = size_t(surface.width / 128) * (surface.height / tile_height);
            host = gpu_tile ? 0 : blit + extent - full_tiles * 65536;
        }
        std::fprintf(stderr, "uma_metal\t%u\t%u\t%" PRIu64 "\t%s\t%s\t%zu\t%zu\t%zu\t%zu\t%u\t%u\t%u\t%d\n",
                     result.queue, result.sequence, resource.address, draw ? (flip ? "flip" : "target") : "fill",
                     resource.resident ? "resident" : draw ? (gpu_tile ? tile_path : "cpu_tile") :
                     (lease ? "fill_lease" : "fill_copy"),
                     extent, host, blit, gpu_tile ? extent : size_t{0}, surface.width, surface.height,
                     surface.row_bytes(), draw ? int(surface.format) : -1);
    }
    std::fprintf(stderr, "uma_metal_time\t%u\t%u\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64
                         "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\n",
                 result.queue, result.sequence, result.gpu_commit_ns, result.gpu_complete_ns, result.gpu_us,
                 tile_begin, tile_end, fill_copy_ns);
}

int run_ordered_compiled(const OrderedFrameReplay& plan, const SubmissionCapture& capture,
                         std::span<const OrderedArtifact> artifacts, std::vector<uint8_t>* rgba,
                         const char* completion_dir, NSString* capture_hash, NSString* manifest_hash,
                         NSString* receipt_hash, bool after_suspend, LinearImages& linear_images,
                         std::span<const OrderedReplayAttachment> initial_attachments = {},
                         ReplayCache* retained = nullptr, OrderedReplayCompletion* completion = nullptr, bool async_gpu = false, bool display = false,
                         const FragmentObserver* observer = nullptr, HostTiming* timing = nullptr,
                         const cpu::GpuLease* direct_flip = nullptr, const cpu::GpuLease* resident_output = nullptr) {
    const auto reject = [](const char* reason, size_t offset = 0) {
        return Error{reason, offset, 0, 0, "renderer"};
    };
    const auto steady_ns = [] {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            ReplayClock::now().time_since_epoch()).count());
    };
    const auto sample_clocks = [&] {
        const auto before = steady_ns();
        const double uptime = NSProcessInfo.processInfo.systemUptime;
        return HostTiming::Calibration{before, steady_ns(), uptime};
    };
    const auto initial = timing ? sample_clocks() : HostTiming::Calibration{};
    const auto encode_start = ReplayClock::now();
    // Pixel-only replay also publishes output and must validate all effects.
    auto labels = resolve_completion_labels(plan, capture);
    std::optional<ReplayCache> ephemeral;
    if (!retained) retained = &ephemeral.emplace(false, ColorWritePolicy::legacy_lighting);
    auto& cache = *retained;
    auto device = cache.device;
    if (!device) return 77;
    std::vector<Snapshot> snapshots;
    for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
    struct PreparedDraw {
        PreparedPipeline graphics;
        StageResources vertex, fragment;
        id<MTLRenderPipelineState> coverage;
    };
    std::vector<PreparedDraw> prepared;
    prepared.reserve(plan.draws.size());
    const auto prepare_draws = [&] {
        const auto lighting = color_actions(cache.color_writes, [&] {
            return plan_legacy_lighting(plan, artifacts, snapshots, after_suspend);
        });
        for (size_t i = 0; i < plan.draws.size(); ++i) {
            const auto& draw = plan.draws[i].packet;
            const auto& compiled = artifacts[i].modules();
            check_realtime_abi(compiled, draw);
            const PrimitiveViews views(draw, snapshots, FramePolicy::generic);
            const auto vertex = stage_resources(compiled.vertex,
                binding(compiled.vertex, CompiledBindingKind::storage_buffer, CompiledBindingRole::guest_buffers, 0, draw.offset),
                snapshots, &plan.fills, {views.viewport_buffer(), views.dimensions_buffer()}, draw.offset, &plan.writes);
            const auto& proof = artifacts[i].storage_proof;
            const auto fragment = ordered_fragment_resources(compiled.fragment, draw, snapshots, &plan.fills, plan.writes,
                                                             proof ? &*proof : nullptr);
            auto pipeline = prepare_pipeline(device, compiled, draw, plan.reset_state, plan.draws[i].target,
                                             views, snapshots, artifacts[i].library, after_suspend, &cache, artifacts[i].stable_library,
                                             completion, i,
                                             lighting(i) == LightAction::preserve_rgb ? PipelineVariant::alpha_only : PipelineVariant::normal,
                                             completion && !ephemeral && cache.composition && i + 1 == plan.draws.size(),
                                             completion && !ephemeral && i + 1 < plan.draws.size(),
                                             artifacts[i].linear[0] && !plan.draws[i].sampled[0] &&
                                             artifacts[i].sampler == CompiledSampler::nearest_clamp);
            plan.writes.require_unchanged(views.vertex_descriptor_address(), 32, draw.offset);
            plan.writes.require_unchanged(views.selectors_address(), 8, draw.offset);
            plan.writes.require_unchanged(pipeline.vertices.address, pipeline.vertices.bytes.size(), draw.offset);
            id<MTLRenderPipelineState> coverage = nil;
            if (lighting(i) == LightAction::cover_tiles)
                coverage = prepare_pipeline(device, compiled, draw, plan.reset_state, plan.draws[i].target,
                    views, snapshots, artifacts[i].library, after_suspend, &cache,
                    artifacts[i].stable_library, completion, i, PipelineVariant::mask_coverage).pipeline;
            prepared.push_back({std::move(pipeline), vertex, fragment, coverage});
        }
    };
    const bool split = async_gpu && completion && !plan.draws.empty() &&
                       !plan.groups.empty() && plan.groups.front().prior_draws == 0;
    if (!split) prepare_draws();

    if (completion_dir || completion) {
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
    for (auto& [address, image] : linear_images) {
        if (image.size > remaining) throw reject("ordered_texture_budget");
        remaining -= image.size;
        if (image.lease) {
            // A buffer-backed view belongs to this submission only. Never
            // install it in the mutable cache used by replaceRegion.
            cache.sampled_bytes.erase(address);
            image.binding = shared_linear(device, cache.registry, *image.lease,
                                          image.width, image.height, image.row_bytes);
            if (image.binding) {
                textures.erase(address);
                continue;
            }
        }
        image.binding = cache.texture(address, MTLPixelFormatRGBA8Unorm, image.width, image.height,
                                      MTLTextureUsageShaderRead);
        if (!image.binding) throw reject("compiled_metal_texture_allocation");
        const auto bytes = image.payload();
        const bool retain = !image.lease && image.size <= snapshot_budget && bytes.size() == image.size;
        if (retain) {
            snapshot_budget -= image.size;
            auto prior = cache.sampled_bytes.find(address);
            if (prior != cache.sampled_bytes.end() && prior->second.size() == bytes.size() &&
                std::memcmp(prior->second.data(), bytes.data(), bytes.size()) == 0)
                continue;
        }
        cache.sampled_bytes.erase(address);
        [image.binding replaceRegion:MTLRegionMake2D(0, 0, image.width, image.height) mipmapLevel:0
                     withBytes:bytes.data() bytesPerRow:image.row_bytes];
        if (retain) cache.sampled_bytes.try_emplace(address, bytes.begin(), bytes.end());
    }
    if (!cache.zero_texture) throw reject("compiled_metal_texture_allocation");
    metal::ColorStreams streams;
    metal::OrderedPasses passes([cache.queue commandBuffer], streams);
    auto& commands = passes.commands;
    if (!commands) throw reject("compiled_metal_command_buffer_failed");
    if (!initial_attachments.empty()) {
        auto blit = [commands blitCommandEncoder];
        if (!blit) throw reject("compiled_metal_blit_failed");
        // One buffer per retained worker, reused only after synchronous retirement.
        // The initial attachment planner has already bounded the aggregate to 8 MiB.
        const bool reuse = retained && completion && cache.optimized;
        size_t next_offset = 0;
        for (const auto& backing : initial_attachments) {
            const auto& surface = backing.surface;
            const auto pitch = surface.row_bytes();
            const size_t size = size_t(pitch) * surface.height;
            if (pitch % 256) throw reject("unsupported_initial_attachment_pitch");
            if (backing.resident) {
                const auto* held = dynamic_cast<const MetalResidentTexture*>(backing.resident.get());
                if (!held) throw reject("invalid_resident_texture");
                held->load(blit, textures.at(surface.address));
                continue;
            }
            if (reuse && !cache.initial_upload)
                cache.initial_upload = [device newBufferWithLength:8u * 1024 * 1024 options:MTLResourceStorageModeShared];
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
    std::optional<MTLClearColor> clear;
    auto fill_group = [&](const auto& group, size_t i) {
        if (encoder.group(group.first, group.count, completion != nullptr))
            throw reject("compiled_ordered_fill_failed", plan.fills.step(group.first).offset);
        auto blit = [commands blitCommandEncoder];
        if (!blit) throw reject("compiled_metal_blit_failed");
        for (const auto& [address, index] : group.last_step) {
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
        return 0;
    };
    passes.execute(plan.draws.size(), plan.groups, fill_group, [&](size_t i) {
        const auto& draw = plan.draws[i];
        const auto& ready = prepared[i];
        const auto& image = binding(artifacts[i].modules().fragment, CompiledBindingKind::sampled_image,
                                    CompiledBindingRole::guest_images, 68, draw.packet.offset);
        std::array<id<MTLTexture>, metal::ordered_image_slots> samples;
        for (size_t slot = 0; slot < image.count; ++slot) {
            const auto& sample = draw.sampled[slot];
            const auto address = artifacts[i].linear[slot];
            samples[slot] = sample ? textures.at(sample->address) :
                            address ? linear_images.at(address).binding : cache.zero_texture;
        }
        const auto target = textures.at(draw.target.address);
        // Consume a replacement clear exactly once, at the proven boundary.
        auto render = passes.begin(target, completion != nullptr, std::exchange(clear, {}));
        if (!render) throw reject("compiled_metal_render_encoder", draw.packet.offset);
        if (observer && ready.fragment.buffer_count >= 2)
            (*observer)(capture.sequence, i, draw.packet.offset, ready.fragment.buffers[1]);
        encode_draw(device, render, draw.packet, ready.graphics, ready.vertex, ready.fragment,
                    std::span(samples).first(image.count), artifacts[i].sampler, nil, &cache,
                    completion ? &cache.uploads : nullptr, ready.coverage);
        return 0;
    });
    Address resident = 0;
    if (completion && cache.optimized && plan.complete && resident_output &&
        resident_output->address != plan.flip_target.address) {
        const auto& lease = *resident_output;
        const auto writer = plan.final_writers.find(lease.address);
        const auto shape = plan.textures.find(lease.address);
        if (lease.owner && lease.base && lease.generation && lease.guest_length <= lease.host_length &&
            lease.offset <= lease.guest_length && lease.size <= lease.guest_length - lease.offset &&
            writer != plan.final_writers.end() && writer->second.writer == SurfaceWriter::draw &&
            shape != plan.textures.end() && shape->second.size == lease.size &&
            MetalResidentTexture::eligible(textures.at(lease.address), shape->second))
            resident = lease.address;
    }
    const auto readback = completion ? OrderedReadback(cache, plan, commands, resident) : OrderedReadback{};
    // The packed image remains available as native RGBA. The independently
    // leased tiled buffer replaces the host swizzle only for full-width tiles.
    const auto& flip_target = plan.flip_target;
    id<MTLBuffer> tiled_flip = nil;
    std::shared_ptr<::ps5::live::UmaTransaction> transaction;
    uint64_t backup_ns = 0;
    if (completion && cache.optimized && flip_target.pixel_bytes() == 4 &&
        flip_target.width % 128 == 0 && flip_target.size >= 16u * 1024 * 1024 &&
        readback.offsets.contains(flip_target.address)) {
        for (const auto& dst : encoder.destinations()) {
            if (dst.address != flip_target.address) continue;
            const auto packed_offset = readback.offsets.at(flip_target.address);
            // A complete plan already checked the registered RGBA pitch,
            // tile geometry and final writer. Qualify only that exact version.
            if (direct_flip && plan.complete && direct_flip->address == flip_target.address &&
                direct_flip->size == flip_target.size && direct_flip->offset % 16 == 0 &&
                flip_target.format == TiledPixelFormat::rgba8_unorm &&
                plan.flip_writer.writer == SurfaceWriter::draw &&
                plan.flip_writer == plan.final_writers.at(flip_target.address)) {
                cache.tiler.check_inputs(flip_target, readback.buffer, packed_offset, dst.buffer);
                if (cache.tiler.prepare(device)) {
                    const auto before = steady_ns();
                    transaction = ::ps5::live::UmaTransaction::prepare(cache.registry, cache.queue, *direct_flip);
                    backup_ns = steady_ns() - before;
                }
            }
            if (transaction) {
                const auto& view = transaction->view;
                if (!cache.tiler.encode(device, commands, flip_target, readback.buffer, packed_offset,
                                        dst.buffer, view.buffer, view.offset))
                    throw reject("realtime_swizzle_output_failed");
                tiled_flip = view.buffer;
            } else {
                auto& leased = cache.completion_bytes->tiled_flip;
                if (!leased || leased.length != flip_target.size)
                    leased = [device newBufferWithLength:flip_target.size options:MTLResourceStorageModeShared];
                if (cache.tiler.encode(device, commands, flip_target, readback.buffer, packed_offset, dst.buffer, leased))
                    tiled_flip = leased;
            }
            break;
        }
    }
    const double encode_end = prefix.buffer ? NSProcessInfo.processInfo.systemUptime : 0;
    const auto wait_start = ReplayClock::now();
    [commands commit];
    if (timing) timing->wait_begin = steady_ns();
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
        if (timing) {
            timing->commit_start = std::chrono::duration_cast<std::chrono::nanoseconds>(
                wait_start.time_since_epoch()).count();
            timing->calibrate(initial, sample_clocks(), completion->gpu_commit_ns, completion->gpu_complete_ns,
                              head != nil, head.GPUStartTime, head.GPUEndTime,
                              commands.GPUStartTime, commands.GPUEndTime);
        }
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
        static const bool trace = ReplayCache::enabled("PS5_UMA_TRACE");
        uint64_t fill_copy_ns = 0;
        const auto retain_output = [&](Address address) {
            if (address != resident) return false;
            // Handoff is after successful GPU completion. This exact texture
            // cannot be used as a writable destination by a later submission.
            auto held = std::make_shared<MetalResidentTexture>(cache.queue, textures.at(address),
                plan.textures.at(address), capture.queue_id, capture.sequence);
            textures.erase(address);
            completion->resources.push_back({address, {}, plan.final_writers.at(address), std::move(held)});
            return true;
        };
        for (size_t i = 0; i < encoder.destinations().size(); ++i) {
            const auto& destination = encoder.destinations()[i];
            const auto extent = plan.fills.extent(i);
            const auto* bytes = static_cast<const uint8_t*>(destination.buffer.contents);
            if (!bytes || destination.address != extent.address || destination.buffer.length != extent.size)
                throw reject("ordered_completion_extent_mismatch");
            if (retain_output(extent.address)) continue;
            const auto writer = plan.final_writers.at(extent.address);
            if (cache.optimized && writer.writer == SurfaceWriter::clear) {
                completion->resources.push_back({extent.address, {bytes, extent.size}, writer});
                continue;
            }
            if (tiled_flip && extent.address == flip_target.address) {
                const auto* guest = static_cast<const uint8_t*>(tiled_flip.contents);
                const auto offset = transaction ? transaction->view.offset : 0;
                const auto length = transaction ? transaction->view.size : tiled_flip.length;
                if (!guest || extent.size != length || writer.writer != SurfaceWriter::draw)
                    throw reject("realtime_swizzle_output_failed");
                completion->resources.push_back({extent.address, {guest + offset, extent.size}, writer});
                continue;
            }
            auto& payload = payloads[i];
            if (payload.size() != extent.size) payload = std::vector<uint8_t>(extent.size);
            if (writer.writer == SurfaceWriter::draw) {
                const auto& surface = plan.textures.at(extent.address);
                tiled_writes.push_back({surface, readback.pixels(surface), payload, {bytes, extent.size}});
            } else {
                const auto before = trace ? steady_ns() : 0;
                std::memcpy(payload.data(), bytes, extent.size);
                if (trace) fill_copy_ns += steady_ns() - before;
            }
            completion->resources.push_back({extent.address, payload, writer});
        }
        for (const auto* backing : drawn_without_fill) {
            const auto& surface = backing->surface;
            if (retain_output(surface.address)) continue;
            // A resident input has only complete tiles. Empty padding is
            // sufficient even if the current output falls back to staging.
            auto& payload = payloads.at(completion->resources.size());
            payload.resize(surface.size);
            tiled_writes.push_back({surface, readback.pixels(surface), payload, backing->bytes});
            completion->resources.push_back({surface.address, payload, plan.final_writers.at(surface.address)});
        }
        const auto tile_begin = trace ? steady_ns() : 0;
        write_realtime_guest_surfaces(tiled_writes, tiled_flip != nil);
        const auto tile_end = trace ? steady_ns() : 0;
        completion->byte_storage = cache.completion_bytes;
        completion->labels = std::move(labels);
        completion->readback_us = elapsed_us(readback_start);
        // All GPU work has joined. Transfer rollback responsibility to
        // the publisher only after every resource has been validated.
        completion->direct_flip = std::move(transaction);
        if (trace) {
            for (const auto& [address, image] : linear_images)
                if (image.lease)
                    std::fprintf(stderr, "uma_input\t%u\t%" PRIu64 "\t%zu\t%s\n", capture.sequence,
                                 address, image.size, image.binding.buffer ? "direct" : "upload");
            for (const auto& backing : initial_attachments)
                if (backing.resident)
                    std::fprintf(stderr, "uma_reuse\t%u\t%u\t%" PRIu64 "\t%zu\n", capture.sequence,
                                 backing.resident->sequence, backing.surface.address, backing.surface.size);
            trace_metal_transfers(*completion, plan, tiled_flip != nil, cache.optimized,
                                  tile_begin, tile_end, fill_copy_ns);
            if (completion->direct_flip)
                std::fprintf(stderr, "uma_direct_time\t%u\t%u\t%" PRIu64 "\t%zu\n",
                             completion->queue, completion->sequence, backup_ns, flip_target.size);
        }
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
        const auto version = word(registered[@"version"]);
        if ((version != 1 && !(has_receipt && version == 2)) ||
            ![digest(bytes) isEqual:registered[@"capture_sha256"]])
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
                    snapshots, &fills, {views.viewport_buffer(), views.dimensions_buffer()}, draw.offset, &writes);
                if (proof) artifact.storage_proof = *proof;
                (void)ordered_fragment_resources(pair.fragment, draw, snapshots, &fills, writes,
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
    State(bool optimized, ColorWritePolicy policy) : cache(optimized, policy) {}
    ReplayCache cache;
};

PersistentOrderedReplay::PersistentOrderedReplay(bool optimized, ColorWritePolicy policy)
    : state(std::make_unique<State>(optimized, policy)) {}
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
            if (const auto* lease = backing.lease) {
                if (!lease->owner || !lease->base || !lease->generation || lease->address != layout.address ||
                    lease->size != layout.size || lease->guest_length > lease->host_length ||
                    lease->offset > lease->guest_length || lease->size > lease->guest_length - lease->offset ||
                    lease->data() != backing.bytes.data())
                    fail("linear_sampled_lease_mismatch");
                layout.lease = lease;
            }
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
            if (surface.size > initial_budget ||
                surface != color_tiles(surface.address, surface.width, surface.height, surface.format))
                fail("invalid_initial_attachment_extent");
            if (const auto& held = backing.resident) {
                if (!backing.bytes.empty() || held->surface != surface || held->queue != capture.queue_id ||
                    !held->sequence || held->sequence >= capture.sequence ||
                    size_t(surface.row_bytes()) * surface.height != surface.size)
                    fail("invalid_resident_attachment");
            } else if (backing.bytes.size() != surface.size) fail("invalid_initial_attachment_extent");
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
                    proof = live_storage_proof(compiled.fragment, packet, *artifact.storage, [&](Word element) {
                        return state->cache.verify_storage_guard(artifact.library, compiled.fragment.spirv, element);
                    });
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
                                            after_suspend, linear, input.initial_attachments, &state->cache, &output, input.async_gpu, input.display,
                                            input.observe_fragment, input.host_timing, input.direct_flip, input.resident_output);
        if (rc) throw Error{rc == 77 ? "metal_unavailable" : "ordered_execution_failed", 0, 0, 0, "renderer"};
        return output;
    }
}
}

namespace ps5::gpu {
void validate_realtime_shader_inputs(const CompiledDraw& compiled, const CommandEvent& draw,
                                     std::span<const Snapshot> memory,
                                     const std::optional<OrderedStorageRange>& storage) {
    check_realtime_abi(compiled, draw);
    const PrimitiveViews views(draw, memory, FramePolicy::generic);
    (void)checked_vertex_layout(compiled, draw, views, memory);
    // No upload or retained guest spans. Replay repeats these checks with
    // actual fills, ordered writes and the submitted texture backings.
    const metal::ReplayWrites writes;
    (void)stage_resources(compiled.vertex,
        binding(compiled.vertex, CompiledBindingKind::storage_buffer, CompiledBindingRole::guest_buffers, 0, draw.offset),
        memory, nullptr, {views.viewport_buffer(), views.dimensions_buffer()}, draw.offset);
    std::optional<StorageProof> proof;
    if (storage) {
        proof = live_storage_proof(compiled.fragment, draw, *storage, [&](Word element) {
            return guarded_storage_load_count(compiled.fragment.spirv, 0, 65, element, 0);
        });
    }
    (void)ordered_fragment_resources(compiled.fragment, draw, memory, nullptr, writes, proof ? &*proof : nullptr);
    (void)compiled_samples(compiled.fragment, draw, memory, &writes);
}

bool ArtifactReadSet::current() const {
    if (files.empty()) return false;
    for (const auto& [path, hash] : files)
        if (content_hash(read(path.c_str())) != hash) return false;
    return true;
}

namespace {
NSString* text_digest(const std::string& text) {
    return digest({reinterpret_cast<const uint8_t*>(text.data()), text.size()});
}

// metal_pack.json_bytes writes a sorted, indented dictionary of ASCII
// tool names, flags, versions and binary digests, with a trailing newline.
NSString* checked_toolchain(NSDictionary* pack) {
    const auto tools = object(pack[@"toolchain"]);
    if (!tools.count || tools.count > 64) fail("invalid_realtime_shader_toolchain");
    const auto quote = [](id field) -> std::string {
        if (![field isKindOfClass:NSString.class] || ![field length] ||
            ![field canBeConvertedToEncoding:NSASCIIStringEncoding])
            fail("invalid_realtime_shader_toolchain");
        auto bytes = [NSJSONSerialization dataWithJSONObject:field
            options:NSJSONWritingFragmentsAllowed | NSJSONWritingWithoutEscapingSlashes error:nil];
        if (!bytes) fail("invalid_realtime_shader_toolchain");
        return {static_cast<const char*>(bytes.bytes), bytes.length};
    };
    std::string json = "{";
    for (NSString* name in [tools.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        if (json.size() > 1) json += ",";
        json += "\n  " + quote(name) + ": " + quote(tools[name]);
    }
    const auto compiler = text_digest(json + "\n}\n");
    if (![compiler isEqual:pack[@"toolchain_sha256"]]) fail("realtime_shader_toolchain_mismatch");
    return compiler;
}

void check_pair(NSString* capture, NSDictionary* entry, NSDictionary* packed, const CompiledDraw& draw,
                const std::filesystem::path& pack_root) {
    if (![entry[@"metal_translation_manifest"] isEqual:packed[@"metal_translation_manifest"]])
        fail("ordered_pack_translation_manifest_mismatch");
    std::string identity = capture.UTF8String;
    for (NSString* name in @[@"vertex", @"fragment"]) {
        const auto stage = object(entry[name]), result = object(packed[name]);
        const auto& module = [name isEqual:@"vertex"] ? draw.vertex : draw.fragment;
        NSString* request = stage[@"request_sha256"];
        if (![request isKindOfClass:NSString.class] || request.length != 64 || !request.UTF8String ||
            std::strspn(request.UTF8String, "0123456789abcdef") != 64 ||
            ![request isEqual:result[@"request_sha256"]] ||
            ![stage[@"module_sha256"] isEqual:result[@"module_sha256"]] ||
            ![stage[@"reflection"] isEqual:result[@"reflection_path"]] ||
            integer(stage[@"guest_entry"], UINT64_MAX) != module.guest_entry ||
            integer(result[@"guest_entry"], UINT64_MAX) != module.guest_entry)
            fail("ordered_pack_stage_identity_mismatch");
        // Minimal v1 packs can omit intermediate files. When present,
        // include them in the same read set as the original module and library.
        const auto verify = [&](NSString* path, NSString* hash, const char* reason) {
            if (!result[path] && !result[hash]) return std::vector<uint8_t>{};
            if (!result[path] || !result[hash]) fail(reason);
            auto bytes = read(artifact_path(pack_root, result[path]).c_str());
            if (![digest(bytes) isEqual:result[hash]]) fail(reason);
            return bytes;
        };
        verify(@"msl_path", @"msl_sha256", "ordered_pack_msl_hash_mismatch");
        const auto abi = verify(@"abi_path", @"abi_sha256", "ordered_pack_abi_hash_mismatch");
        if (!abi.empty() && ![json_bytes(abi) isEqual:result[@"binding_remap"]])
            fail("ordered_pack_abi_mismatch");
        verify(@"air_path", @"air_sha256", "ordered_pack_air_hash_mismatch");
        verify(@"translated_spirv_path", @"translated_spirv_sha256", "ordered_pack_stage_identity_mismatch");
        identity += request.UTF8String;
    }
    if (![text_digest(identity) isEqual:entry[@"pair_id"]]) fail("ordered_pack_draw_identity_mismatch");
}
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
        if (!std::ranges::equal(encode_submission(capture), bytes))
            fail("compiled_draw_capture_mismatch");
        const auto pack_hash = digest(pack_bytes);
        const auto compiler = checked_toolchain(pack);
        if ((expected_pack && ![pack_hash isEqual:[NSString stringWithUTF8String:expected_pack]]) ||
            (expected_toolchain && ![compiler isEqual:[NSString stringWithUTF8String:expected_toolchain]]))
            fail("realtime_prewarm_identity_mismatch");
        // The front end is pinned separately from the Metal toolchain.
        if (![@"7251c7a862859da6026950850db2287ae027ba14" isEqual:manifest[@"compiler_revision"]] ||
            ![@"vulkan1.1" isEqual:manifest[@"spirv_target"]])
            fail("realtime_shader_compiler_mismatch");
        const auto manifest_hash = digest(manifest_bytes);
        const auto capture_hash = digest(bytes);
        // The input bytes are immutable for the whole import. Use the very
        // same capture hash already checked against both manifests.
        const auto current = [&](NSDictionary* document) {
            return word(document[@"version"]) == 1 && word(document[@"queue"]) == capture.queue_id &&
                word(document[@"sequence"]) == capture.sequence && word(document[@"origin"]) == Word(Origin::live) &&
                capture.origin == Origin::live && integer(document[@"submit_pc"], UINT64_MAX) == capture.submit_pc &&
                [capture_hash isEqual:document[@"capture_sha256"]];
        };
        const auto entries = array(manifest[@"draws"], 128);
        const auto packed = array(pack[@"draws"], 128);
        if (!current(manifest) || !current(pack) || ![manifest_hash isEqual:pack[@"source_frame_sha256"]] ||
            !entries.count || entries.count != packed.count || word(manifest[@"draw_count"]) != entries.count ||
            word(pack[@"draw_count"]) != entries.count)
            fail("ordered_metal_pack_capture_mismatch");

        std::optional<StorageProof> proof;
        if (storage_proof_path)
            proof = load_storage_proof(storage_proof_path, capture, bytes, manifest_path, manifest, manifest_hash);

        std::vector<Snapshot> snapshots;
        for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
        const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
                                                          capture.commands.address, FramePolicy::generic);
        RealtimeShaderKeys keys(capture, snapshots);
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
            check_pair(capture_hash, entry, object(packed[i]), draw, pack_root);
            bool reusable = false;
            std::optional<Word> basis;
            auto library = load_pack_library(pack_root, pack, object(packed[i]), entry, root, draw, range_proof, &reusable,
                packet->get(0xc242) == 4 ? &basis : nullptr);
            const size_t code_bytes = (draw.vertex.spirv.size() + draw.fragment.spirv.size()) * sizeof(Word);
            if (code_bytes > budget || library.size() > budget - code_bytes) fail("ordered_frame_artifact_budget");
            budget -= code_bytes + library.size();
            std::optional<OrderedStorageRange> storage;
            if (range_proof) storage = OrderedStorageRange{range_proof->array_element, range_proof->bytes};
            validate_realtime_shader_inputs(draw, *packet, snapshots, storage);
            auto code = std::make_shared<const std::vector<uint8_t>>(std::move(library));
            auto imported = std::make_shared<const RealtimeShaderImport>(RealtimeShaderImport{
                *packet, keys.key(*packet), pack_hash.UTF8String, compiler.UTF8String, capture_hash.UTF8String,
                [vertex[@"module_sha256"] UTF8String], [fragment[@"module_sha256"] UTF8String],
                code, storage, reusable, basis});
            result.push_back({std::move(draw), std::move(code), storage, {}, reusable, basis, false, std::move(imported)});
        }
        if (result.size() != entries.count) fail("extra_ordered_draw_artifact");
        return result;
    }
}
}

namespace ps5::gpu {
namespace {
struct IndexedSlots {
    StageStorage<8> storage{};
    Word texture{}, sampler{}, layered{};
    bool push{};
};

IndexedSlots indexed_slots(const CompiledModule& module, NSDictionary* abi, id<MTLFunction> function,
                           const std::vector<std::vector<uint8_t>>& buffers) {
    IndexedSlots slots;
    const bool vertex = module.stage == CompiledStage::vertex;
    const auto resources = array(abi[@"resources"],4);
    if (![function.name isEqual:abi[@"entry_point"]] || resources.count != module.bindings.size())
        fail("invalid_indexed_metal_abi");
    if (id native = abi[@"native_barycentric"])
        if (boolean(native) && (vertex || !function.device.supportsShaderBarycentricCoordinates))
            fail("unsupported_indexed_barycentric");
    slots.push = abi[@"push_constant"] != NSNull.null;
    if (slots.push) {
        auto push = object(abi[@"push_constant"]);
        if (word(push[@"metal_index"]) || word(push[@"declared_bytes"]) != 128 ||
            word(push[@"dwords"]) != 32 || word(push[@"active_member_ranges"]) != 1)
            fail("invalid_indexed_metal_push");
        std::ranges::copy(module.push_constants,slots.storage.push.begin());
    } else if (!buffers.empty() || (module.bindings.empty() && !module.push_constants.empty()))
        fail("missing_indexed_metal_push");
    if (buffers.empty() ? abi[@"buffer_size_table_index"] != NSNull.null :
        word(abi[@"buffer_size_table_index"]) != 25) fail("invalid_indexed_size_table");
    std::set<Word> consumed, textures;
    for (id item in resources) {
        auto row = object(item);
        const auto slot = word(row[@"binding"]), index = word(row[@"metal_index"]);
        const auto it = std::ranges::find(module.bindings,slot,&CompiledBinding::binding);
        if (word(row[@"set"]) || it == module.bindings.end() || !consumed.insert(slot).second ||
            word(row[@"count"]) != it->count || boolean(row[@"needs_byte_size"]) !=
                (it->kind == CompiledBindingKind::storage_buffer)) fail("invalid_indexed_metal_resource");
        if (it->kind == CompiledBindingKind::storage_buffer) {
            if (![@"storage_buffer" isEqual:row[@"type"]] || index != 1 || it->count != buffers.size())
                fail("invalid_indexed_metal_storage");
            slots.storage.buffer_count = buffers.size();
            for (size_t i = 0; i < buffers.size(); ++i) {
                slots.storage.buffers[i] = buffers[i];
                slots.storage.sizes[index+i] = Word(buffers[i].size());
            }
        } else if (it->kind == CompiledBindingKind::sampled_image) {
            if (![@"sampled_image" isEqual:row[@"type"]] || index >= 128 || it->count>128-index ||
                ![@"float" isEqual:row[@"sample_scalar"]])
                fail("invalid_indexed_metal_image");
            for (Word i=0; i<it->count; ++i)
                if (!textures.insert(index+i).second) fail("indexed_pair_slot_collision");
            if (it->image_shape==1 && [@"2d" isEqual:row[@"shape"]]) slots.texture=index;
            else if (it->image_shape==2 && [@"2d_array" isEqual:row[@"shape"]]) slots.layered=index;
            else fail("invalid_indexed_metal_image");
        } else {
            if (![@"sampler" isEqual:row[@"type"]] || index >= 16 || it->count>16-index) fail("invalid_indexed_metal_sampler");
            slots.sampler = index;
        }
    }
    return slots;
}

MTLVertexFormat indexed_vertex_format(Word format) {
    switch (format) {
    case 20: return MTLVertexFormatUInt;
    case 27: return MTLVertexFormatUShort2;
    case 29: return MTLVertexFormatHalf2;
    case 56: return MTLVertexFormatUChar4Normalized;
    case 57: return MTLVertexFormatChar4Normalized;
    case 60: return MTLVertexFormatUChar4;
    case 64: return MTLVertexFormatFloat2;
    case 74: return MTLVertexFormatFloat3;
    case 77: return MTLVertexFormatFloat4;
    default: fail("unsupported_indexed_metal_format");
    }
}
}

namespace {
// All borrowed spans and the binding closure refer to this stack frame.
// Encode synchronously while the resolved buffers and sampled views exist.
void with_indexed_bindings(id<MTLCommandQueue> queue, IndexedBatchItem item, NSDictionary* vertex_abi,
        const IndexedBindingInputs& in, auto&& encode,
        IndexedInstanceBounds policy = IndexedInstanceBounds::strict) {
    @autoreleasepool {
        const auto device = queue.device;
        if (!device.hasUnifiedMemory || item.vertex.device != device || item.fragment.device != device)
            fail("invalid_indexed_device_or_stage");
        const auto data = indexed_resources::Resolver(in,policy).resolve();
        const auto vs = indexed_slots(in.draw.vertex,vertex_abi,item.vertex,data.vertex);
        const auto ps = indexed_slots(in.draw.fragment,item.fragment_abi,item.fragment,data.fragment);
        auto layout = [MTLVertexDescriptor vertexDescriptor];
        auto inputs = array(vertex_abi[@"inputs"],16);
        if (inputs.count != data.streams.size()) fail("invalid_indexed_metal_inputs");
        std::vector<DrawUpload> streams;
        // Storage occupies slots 1..8. Keep slot 25 for OpArrayLength.
        constexpr size_t first = 9;
        for (const auto& stream : data.streams) {
            bool found = false;
            for (id entry in inputs) {
                auto port = object(entry);
                if (word(port[@"location"]) != stream.location) continue;
                const bool integer = stream.format == 20 || stream.format == 27 || stream.format == 60;
                NSString* type = integer ? @"uint" : @"float";
                if (found || ![type isEqual:port[@"scalar"]] || word(port[@"width"]) != 32 ||
                    word(port[@"components"]) != 4) fail("invalid_indexed_metal_input");
                found = true;
            }
            if (!found) fail("missing_indexed_metal_input");
            const auto slot = first+streams.size();
            auto attr = layout.attributes[stream.location];
            attr.format = indexed_vertex_format(stream.format);
            attr.bufferIndex = slot;
            layout.layouts[slot].stride = stream.stride;
            layout.layouts[slot].stepFunction = stream.instance ? MTLVertexStepFunctionPerInstance :
                                                                  MTLVertexStepFunctionPerVertex;
            layout.layouts[slot].stepRate = 1;
            streams.push_back(DrawUploads::standalone(device,stream.bytes,stream.prefix));
            if (!streams.back().buffer) fail("indexed_vertex_allocation");
        }
        id<MTLTexture> image = nil;
        id<MTLSamplerState> sampler = nil;
        std::array<id<MTLTexture>,8> textures{};
        id<MTLTexture> layered = nil;
        id<MTLSamplerState> linear_sampler = nil;
        const auto* ordered = std::get_if<IndexedOrderedSamples>(&data.sample);
        if (ordered) {
            auto desc = [MTLSamplerDescriptor new];
            desc.normalizedCoordinates = YES;
            desc.sAddressMode = desc.tAddressMode = desc.rAddressMode = MTLSamplerAddressModeClampToEdge;
            desc.minFilter = desc.magFilter = MTLSamplerMinMagFilterNearest;
            desc.mipFilter = MTLSamplerMipFilterNearest;
            desc.lodMaxClamp = 4095.f/256.f;
            sampler = [device newSamplerStateWithDescriptor:desc];
            if (!sampler) fail("indexed_sample_upload");
            if (ordered->linear_mask) {
                desc.minFilter = desc.magFilter = MTLSamplerMinMagFilterLinear;
                linear_sampler = [device newSamplerStateWithDescriptor:desc];
                if (!linear_sampler) fail("indexed_sample_upload");
            }
            for (size_t i=0; i<ordered->images.size(); ++i) {
                const auto& [view,bytes,encoding] = ordered->images[i];
                using Encoding = IndexedOrderedSamples::Image::Encoding;
                const bool rg = view.format==TiledPixelFormat::rg16_float;
                const auto format = rg ? MTLPixelFormatRG16Float :
                    encoding==Encoding::r8 ? MTLPixelFormatR8Unorm :
                    encoding==Encoding::bgra_srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
                auto texture = metal::color_texture(device,format,view.width,view.height,MTLTextureUsageShaderRead);
                std::vector<uint8_t> linear;
                if (rg) {
                    linear.resize(size_t(view.row_bytes())*view.height);
                    realtime_detail::unpack_attachment(view,bytes,linear);
                }
                if (encoding==Encoding::r8) {
                    if (!texture || bytes.size()!=size_t(view.width)*view.height) fail("indexed_sample_upload");
                    [texture replaceRegion:MTLRegionMake2D(0,0,view.width,view.height) mipmapLevel:0
                                 withBytes:bytes.data() bytesPerRow:view.width];
                } else if (!metal::upload_color8(texture,0,rg ? linear : bytes,view.row_bytes()))
                    fail("indexed_sample_upload");
                textures.at(i)=texture;
            }
            if (ordered->layered)
                layered=indexed_array_texture(device,*ordered->layered,[&](auto upload) {
                    in.stream_array(*ordered->layered,upload);
                });
        } else if (!std::holds_alternative<std::monostate>(data.sample)) {
            auto desc = [MTLSamplerDescriptor new];
            desc.normalizedCoordinates = YES;
            desc.sAddressMode = desc.tAddressMode = MTLSamplerAddressModeClampToEdge;
            desc.minFilter = desc.magFilter = MTLSamplerMinMagFilterLinear;
            auto upload = [&](MTLPixelFormat format, Word width, Word height, std::span<const uint8_t> pixels) {
                image = metal::color_texture(device,format,width,height,MTLTextureUsageShaderRead);
                if (!metal::upload_color8(image,0,pixels,width*4)) fail("indexed_sample_upload");
            };
            if (const auto* display = std::get_if<IndexedDisplaySample>(&data.sample)) {
                if (display->width==1) {
                    upload(MTLPixelFormatRGBA8Unorm,1,1,std::span(display->tiles).first(4));
                } else {
                    desc.sAddressMode = desc.tAddressMode = MTLSamplerAddressModeRepeat;
                    desc.maxAnisotropy = 8;
                    desc.mipFilter = MTLSamplerMipFilterNearest;
                    desc.lodMaxClamp = 4095.f/256.f;
                    image = metal::sampled_color8(device,MTLPixelFormatBGRA8Unorm_sRGB,
                        display->width,display->height,true,display->tiles,scoped_mip_level);
                    if (!image) fail("indexed_sample_upload");
                }
            } else if (const auto* bgra = std::get_if<IndexedBgraSample>(&data.sample)) {
                const auto& view = bgra->layout;
                // The single allocated level bounds the shader's biased sample.
                // Keep the S# filters independent of the number of T# levels.
                desc.rAddressMode = MTLSamplerAddressModeRepeat;
                desc.maxAnisotropy = 8;
                desc.mipFilter = MTLSamplerMipFilterNearest;
                desc.lodMaxClamp = 4095.f/256.f;
                upload(view.srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm,
                       view.width,view.height,unpack_indexed_bgra(view,bgra->tiles));
            } else {
                const auto& [info,tiles] = std::get<IndexedSampleView>(data.sample);
                const auto surface = rgba_tiles(info.color.address,info.width,info.height);
                std::vector<uint8_t> pixels(size_t(surface.row_bytes())*surface.height);
                realtime_detail::unpack_attachment(surface,tiles,pixels);
                desc.mipFilter = MTLSamplerMipFilterNotMipmapped;
                upload(MTLPixelFormatRGB10A2Unorm,info.width,info.height,pixels);
            }
            sampler = [device newSamplerStateWithDescriptor:desc];
            if (!sampler) fail("indexed_sample_upload");
        }
        item.layout = layout;
        item.indices = data.indices;
        item.index_width = in.packet.width;
        item.instances = in.packet.instances;
        item.base_vertex = in.base;
        item.bind = [&](id<MTLRenderCommandEncoder> encoder) {
            if (vs.push) bind_stage(device,encoder,vs.storage,true,in.draw.packet_word_offset,nullptr);
            if (ps.push) bind_stage(device,encoder,ps.storage,false,in.draw.packet_word_offset,nullptr);
            for (size_t i = 0; i < streams.size(); ++i)
                [encoder setVertexBuffer:streams[i].buffer offset:streams[i].offset atIndex:first+i];
            if (ordered) {
                if (layered) [encoder setFragmentTexture:layered atIndex:ps.layered];
                for (size_t i=0; i<ordered->images.size(); ++i)
                    [encoder setFragmentTexture:textures[i] atIndex:ps.texture+i];
                for (size_t i=0; i<ordered->sampler_count; ++i)
                    [encoder setFragmentSamplerState:((ordered->linear_mask & (1u<<i)) ? linear_sampler : sampler)
                                           atIndex:ps.sampler+i];
            } else if (image) {
                [encoder setFragmentTexture:image atIndex:ps.texture];
                [encoder setFragmentSamplerState:sampler atIndex:ps.sampler];
            }
        };
        encode(item);
    }
}

void validate_indexed_outputs(const IndexedBatchItem& draw, IndexedAttachmentFormat format) {
    // All physical MRT0 channels must reach memory. Require a dense declaration
    // and matching float4 ABI even for the discarded MRTs.
    const bool rg = format == IndexedAttachmentFormat::rg16_float_linear && draw.target_mask == 3;
    if ((!rg && draw.target_mask != 15) || (draw.export_formats & 15) != 4 ||
        ![draw.fragment.name isEqual:draw.fragment_abi[@"entry_point"]])
        fail("unsupported_indexed_outputs");
    Word seen = 0;
    for (id port in array(draw.fragment_abi[@"outputs"],8)) {
        auto output = object(port);
        const auto shift = 4 * integer(output[@"location"],7);
        const auto format = (draw.export_formats >> shift) & 15;
        if ((seen & (15u << shift)) || (format != 4 && format != 5) ||
            ![@"float" isEqual:output[@"scalar"]] || word(output[@"components"]) != 4 ||
            word(output[@"width"]) != 32)
            fail("invalid_indexed_export");
        seen |= 15u << shift;
    }
    if (!seen || (seen & (seen+1)) || seen != draw.shader_mask || (draw.export_formats & ~seen))
        fail("mismatched_indexed_exports");
}

MTLPixelFormat validate_indexed_plane(const IndexedAttachment& a, size_t size) {
    if (!size || size > (4u<<20) || size != a.color.bytes || !a.width || !a.height ||
        a.width > 16384 || a.height > 16384 || a.row_bytes != 4*a.width)
        fail("invalid_indexed_plane");
    if (a.format == IndexedAttachmentFormat::rgb10a2_dcc) {
        const auto layout = rgb10a2_dcc_layout(a.color.address,a.keys.address,a.width,a.height);
        if (size != layout.color.bytes || a.keys.bytes != layout.keys.bytes)
            fail("invalid_indexed_plane");
        return MTLPixelFormatRGB10A2Unorm;
    }
    if (a.format == IndexedAttachmentFormat::bgra8_tiled) {
        if (a.keys.address || a.keys.bytes || rgba_tiles(a.color.address,a.width,a.height).size != size)
            fail("invalid_indexed_plane");
        return MTLPixelFormatBGRA8Unorm;
    }
    const bool rg = a.format == IndexedAttachmentFormat::rg16_float_linear;
    if ((!rg && a.format != IndexedAttachmentFormat::bgra8_linear) || !a.color.address ||
        a.color.address%256 || a.row_bytes%256 || a.keys.address || a.keys.bytes ||
        size != size_t(a.row_bytes)*a.height)
        fail("invalid_indexed_plane");
    check_resource_range(a.color.address,size);
    return rg ? MTLPixelFormatRG16Float : MTLPixelFormatBGRA8Unorm;
}

void encode_indexed_draw(metal::OrderedPasses& passes, id<MTLTexture> output,
                         const IndexedAttachment& target, const IndexedBatchItem& d,
                         MTLLoadAction load = MTLLoadActionLoad) {
    validate_indexed_outputs(d,target.format);
    const auto blend = decode_blend_equations(d.blend_control,0);
    const auto& r = d.raster;
    if (r.topology != PrimitiveTopology::triangle_list || r.first_vertex || !r.vertex_count ||
        r.vertex_count%3 || !d.instances || r.vertex_count > generic_vertex_budget/d.instances ||
        (d.index_width != 2 && d.index_width != 4) || d.indices.size() != size_t(r.vertex_count)*d.index_width ||
        d.base_vertex > INT32_MAX || !d.bind || !std::isfinite(r.x) || !std::isfinite(r.y) ||
        !(r.width > 0 && r.width <= 16384 && r.height > 0 && r.height <= 16384) ||
        !r.scissor_width || !r.scissor_height || r.left >= target.width || r.top >= target.height ||
        r.scissor_width > target.width-r.left || r.scissor_height > target.height-r.top)
        fail("invalid_indexed_geometry");
    auto device = output.device;
    if (!device.hasUnifiedMemory || d.vertex.device != device || d.fragment.device != device ||
        d.vertex.functionType != MTLFunctionTypeVertex || d.fragment.functionType != MTLFunctionTypeFragment)
        fail("invalid_indexed_device_or_stage");
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = d.vertex;
    desc.fragmentFunction = d.fragment;
    desc.vertexDescriptor = d.layout;
    desc.colorAttachments[0].pixelFormat = output.pixelFormat;
    configure_blend(desc.colorAttachments[0],blend);
    auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:nil];
    if (!pipeline) fail("indexed_pipeline_setup");

    auto index = [device newBufferWithBytes:d.indices.data() length:d.indices.size()
                                   options:MTLResourceStorageModeShared];
    auto encoder = passes.begin(output,false,load == MTLLoadActionClear
        ? std::optional{MTLClearColorMake(0,0,0,0)} : std::nullopt);
    if (!index || !encoder) fail("indexed_encoder_setup");
    const auto primitive = metal::bind_raster(encoder,pipeline,r,nil);
    [encoder setFrontFacingWinding:d.front_clockwise ? MTLWindingClockwise : MTLWindingCounterClockwise];
    [encoder setCullMode:d.cull_back ? MTLCullModeBack : MTLCullModeNone];
    d.bind(encoder);
    [encoder drawIndexedPrimitives:primitive indexCount:r.vertex_count
        indexType:d.index_width == 2 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32
        indexBuffer:index indexBufferOffset:0 instanceCount:d.instances baseVertex:d.base_vertex baseInstance:0];
    passes.close();
}

// A store/load boundary between draws preserves attachment precision. The
// same shared texture survives command-buffer retirement until finish().
template<class Draw>
std::vector<uint8_t> replay_indexed_layers(id<MTLCommandQueue> queue, const IndexedAttachment& target,
        std::span<const uint8_t> initial, std::span<const Draw> draws, auto&& prepare) {
    @autoreleasepool {
        const auto format = validate_indexed_plane(target,initial.size());
        if (!queue.device.hasUnifiedMemory) fail("invalid_indexed_device_or_stage");
        const auto w = target.width, h = target.height;
        std::optional<TiledSurface> tiles;
        std::vector<uint8_t> linear;
        if (target.format == IndexedAttachmentFormat::bgra8_tiled ||
            target.format == IndexedAttachmentFormat::rgb10a2_dcc) {
            tiles = rgba_tiles(target.color.address,w,h);
            linear.resize(size_t(target.row_bytes)*h);
            realtime_detail::unpack_attachment(*tiles,initial,linear);
        }
        metal::OrderedColorLayers layers(queue,format,w,h,tiles ? std::span<const uint8_t>(linear) : initial);
        layers.append(draws,[&](metal::OrderedPasses& passes, id<MTLTexture> output,
                                const Draw& draw, MTLLoadAction load) {
            if (load != MTLLoadActionLoad) fail("invalid_indexed_load");
            prepare(draw,[&](const IndexedBatchItem& item) {
                encode_indexed_draw(passes,output,target,item);
            });
        });
        auto pixels = layers.finish();
        if (!tiles) return pixels;
        std::vector<uint8_t> result(initial.size());
        const RealtimeSurfaceWrite write{*tiles,pixels,result,initial};
        write_realtime_guest_surfaces({&write,1});
        return result;
    }
}
}

std::vector<uint8_t> replay_indexed_batch(id<MTLCommandQueue> queue, const IndexedAttachment& target,
        std::span<const uint8_t> initial, std::span<const IndexedBatchItem> items) {
    if (items.size() != 1) fail("expected_single_indexed_draw");
    return replay_indexed_layers(queue,target,initial,items,
        [](const auto& item, auto encode) { encode(item); });
}

std::vector<uint8_t> replay_bound_indexed_batch(id<MTLCommandQueue> queue, const IndexedAttachment& target,
        std::span<const uint8_t> initial, IndexedBatchItem item, NSDictionary* vertex_abi,
        const IndexedBindingInputs& in) {
    std::vector<uint8_t> pixels;
    with_indexed_bindings(queue,std::move(item),vertex_abi,in,[&](const IndexedBatchItem& bound) {
        pixels = replay_indexed_batch(queue,target,initial,{&bound,1});
    });
    return pixels;
}

static void validate_retained_draws(std::span<const RetainedIndexedDraw> draws) {
    if (draws.empty()) fail("empty_indexed_batch");
    // Match plan_scoped_indexed across all binding windows. Retiring a
    // command group releases its resources, not the submission budget.
    constexpr size_t max_draws = 4096;
    if (draws.size() > max_draws) fail("indexed_batch_draw_limit");
    size_t indices_left = generic_vertex_budget;
    const auto& target = draws.front().target;
    const auto& first = draws.front().inputs.draw;
    auto same = [](BufferRange a, BufferRange b) { return a.address == b.address && a.bytes == b.bytes; };
    for (size_t i = 0; i < draws.size(); ++i) {
        const auto& t = draws[i].target;
        const auto& d = draws[i].inputs.draw;
        const auto& p = draws[i].inputs.packet;
        if (!p.count || !p.instances || p.count > indices_left/p.instances)
            fail("indexed_batch_vertex_limit");
        indices_left -= size_t(p.count)*p.instances;
        if (!same(target.color,t.color) || !same(target.keys,t.keys) || t.format != target.format ||
            t.width != target.width || t.height != target.height || t.row_bytes != target.row_bytes)
            fail("indexed_attachment_change");
        if (d.queue != first.queue || d.sequence != first.sequence ||
            (i && d.packet_word_offset <= draws[i-1].inputs.draw.packet_word_offset))
            fail("invalid_indexed_batch_order");
    }
}

static void bind_retained_draw(id<MTLCommandQueue> queue, const RetainedIndexedDraw& draw, auto encode) {
    const auto& target = draw.target;
    // A retained target is newer than its journal snapshot after the
    // first draw. Never satisfy feedback from the stale backing plane.
    auto disjoint = [&](BufferRange input) {
        check_resource_range(input.address,input.bytes);
        for (const auto& plane : {target.color,target.keys})
            if (plane.bytes && input.address < plane.address+plane.bytes &&
                plane.address < input.address+input.bytes)
                fail("indexed_batch_feedback");
    };
    auto inputs = draw.inputs;
    if (inputs.read) inputs.read = [&](Address address, std::span<uint8_t> bytes) {
        disjoint({address,bytes.size()});
        draw.inputs.read(address,bytes);
    };
    if (inputs.read_vertex) inputs.read_vertex = [&](Address address, std::span<uint8_t> bytes, IndexedVertexRead role) {
        disjoint({address,bytes.size()});
        draw.inputs.read_vertex(address,bytes,role);
    };
    if (inputs.dcc_sample) inputs.dcc_sample = [&] {
        auto sample = draw.inputs.dcc_sample();
        disjoint(sample.layout.color);
        disjoint(sample.layout.keys);
        return sample;
    };
    with_indexed_bindings(queue,draw.item,draw.vertex_abi,inputs,encode,IndexedInstanceBounds::zero_select);
}

std::vector<uint8_t> replay_retained_indexed_batch(id<MTLCommandQueue> queue,
        std::span<const uint8_t> initial, std::span<const RetainedIndexedDraw> draws) {
    validate_retained_draws(draws);
    return replay_indexed_layers(queue,draws.front().target,initial,draws,[&](const auto& draw, auto encode) {
        bind_retained_draw(queue,draw,encode);
    });
}

std::unique_ptr<metal::OrderedRuns> prepare_compiled_display(id<MTLCommandQueue> queue,
        std::shared_ptr<const IndexedLayers> layers, metal::InitialColor8 initial) {
    if (!layers || !queue.device.hasUnifiedMemory) fail("invalid_indexed_device_or_stage");
    const auto draws = std::span(layers->draws);
    validate_retained_draws(draws);
    const auto& target = draws.front().target;
    if (target.format != IndexedAttachmentFormat::bgra8_tiled ||
        target.row_bytes != 4*target.width || target.color.bytes > (64u<<20) ||
        target.color.bytes != rgba_tiles(target.color.address,target.width,target.height).size)
        fail("invalid_indexed_display_surface");
    return metal::prepare_color_runs(queue,MTLPixelFormatBGRA8Unorm,target.width,target.height,draws,
        [queue,layers](metal::OrderedPasses& passes,id<MTLTexture> output,
                       const RetainedIndexedDraw& draw,MTLLoadAction load) {
            bind_retained_draw(queue,draw,[&](const auto& item) {
                encode_indexed_draw(passes,output,draw.target,item,load);
            });
        },initial);
}
}

#include "indexed_pair_import.inc"
