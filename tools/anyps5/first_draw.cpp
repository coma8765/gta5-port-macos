#include "indexed_stage_request.hpp"
#include "indexed_literal_sampler.hpp"
#include "indexed_vertex_launch.hpp"
#include "../../experiments/live/scoped_indexed_context_wire.hpp"
#include "../../experiments/live/scoped_indexed_compute.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "Optimization/RequestMemoryView.hpp"
#include <charconv>
#include <type_traits>

#include "CacheKey.hpp"
#include "ShaderDiskCache.hpp"
#include "SceShaders.hpp"
#include "prx/libSceAgc/Shader/include/ShaderConstants.hpp"
#include "gpu/vertex_range.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sstream>

namespace {

using namespace ShaderRecompiler;
using ps5::gpu::Address;
using ps5::gpu::CommandEvent;
using ps5::gpu::Resource;
using ps5::gpu::SubmissionCapture;
using ps5::gpu::Word;

struct VertexSummary {
    ShaderVertexStageInfo info{};
    std::size_t descriptor_ranges = 0;
    std::size_t selected_ranges = 0;
    std::size_t selected_bytes = 0;
    Address selected_address = 0;
};

const Resource& containing_resource(const SubmissionCapture& capture, Address address, std::size_t bytes) {
    for (const auto& resource : capture.resources) {
        if (address < resource.address) continue;
        const auto offset = address - resource.address;
        if (offset <= resource.bytes.size() && bytes <= resource.bytes.size() - offset) return resource;
    }
    throw Error{"vertex_range_not_owned", 0, address, bytes, "resource"};
}

std::uint32_t read_word(const SubmissionCapture& capture, Address address) {
    const auto& resource = containing_resource(capture, address, sizeof(Word));
    const auto offset = static_cast<std::size_t>(address - resource.address);
    Word value = 0;
    for (unsigned i = 0; i < sizeof(Word); ++i) value |= Word(resource.bytes[offset + i]) << (8u * i);
    return value;
}

template <typename T>
T read_header(const ProgramObservation& program, const void* pointer) {
    const auto address = reinterpret_cast<Address>(pointer);
    if (address < program.header || address - program.header > program.header_bytes || sizeof(T) > program.header_bytes - (address - program.header))
        throw std::runtime_error("vertex_header_pointer_outside_resource");
    T value{};
    std::memcpy(&value, program.header_resource->bytes.data() + (address - program.header), sizeof(T));
    return value;
}

template <typename T>
std::vector<T> read_header_array(const ProgramObservation& program, const void* pointer, std::size_t count) {
    const auto address = reinterpret_cast<Address>(pointer);
    if (count > (std::numeric_limits<std::size_t>::max() / sizeof(T)) || address < program.header || address - program.header > program.header_bytes || count * sizeof(T) > program.header_bytes - (address - program.header))
        throw std::runtime_error("vertex_header_array_outside_resource");
    std::vector<T> result(count);
    if (count != 0) std::memcpy(result.data(), program.header_resource->bytes.data() + (address - program.header), count * sizeof(T));
    return result;
}

VertexSummary decode_vertex(const SubmissionCapture& capture, const CommandEvent& draw, const ProgramObservation& primitive, bool require_payload = true) {
    if (draw.kind != ps5::gpu::CommandKind::draw) throw std::runtime_error("not_a_draw");
    const auto shader = read_header<Shader>(primitive, reinterpret_cast<const void*>(primitive.header));
    if (shader.type != 2u) throw std::runtime_error("vertex_program_type_not_plain");
    const auto user_data = read_header<ShaderUserData>(primitive, shader.user_data);
    if (user_data.direct_resource_count > ShaderRegs::AGC_DIRECT_RESOURCE_TYPE_COUNT)
        throw std::runtime_error("vertex_direct_resource_count");
    const auto direct = read_header_array<std::uint16_t>(primitive, user_data.direct_resource_offset, user_data.direct_resource_count);
    std::uint32_t buffer_reg = UINT32_MAX;
    std::uint32_t attrib_reg = UINT32_MAX;
    for (std::size_t i = 0; i < direct.size(); ++i) {
        if (direct[i] == ShaderRegs::AGC_ILLEGAL_DIRECT_OFFSET) continue;
        if (i == static_cast<std::size_t>(ShaderRegs::AgcDirectResourceType::PtrVertexBufferTable)) buffer_reg = direct[i];
        if (i == static_cast<std::size_t>(ShaderRegs::AgcDirectResourceType::PtrVertexAttribDescTable)) attrib_reg = direct[i];
    }
    if (buffer_reg == UINT32_MAX || attrib_reg == UINT32_MAX) throw std::runtime_error("vertex_tables_not_declared");
    const auto count = require_user_count(draw, 0x08bu);
    const auto users = user_words(draw, 0x08cu, count);
    if (buffer_reg + 1u >= users.size() || attrib_reg + 1u >= users.size()) throw std::runtime_error("vertex_user_span_short");
    const auto table_address = [&](std::uint32_t reg) {
        return Address(users[reg]) | (Address(users[reg + 1u]) << 32u);
    };
    const auto buffer_table = table_address(buffer_reg);
    const auto attrib_table = table_address(attrib_reg);
    const auto semantics = read_header_array<ShaderSemantic>(primitive, shader.input_semantics, shader.num_input_semantics);
    if (semantics.empty() || semantics.size() > ShaderVertexStageInfo::MaxResources) throw std::runtime_error("vertex_semantics_invalid");

    VertexSummary result{};
    result.info.fetchEmbedded = true;
    result.info.fetchAttribReg = attrib_reg;
    result.info.fetchBufferReg = buffer_reg;
    std::vector<std::uint32_t> seen_indices;
    std::vector<std::array<Word, 4>> unique_sharps;
    for (const auto& semantic : semantics) {
        const auto attrib_delta = static_cast<Address>(semantic.semantic) * sizeof(Word);
        if (attrib_delta > std::numeric_limits<Address>::max() - attrib_table) throw std::runtime_error("vertex_attribute_address_overflow");
        const auto attrib_address = attrib_table + attrib_delta;
        const auto attrib = read_word(capture, attrib_address);
        const auto index = attrib & 0x1fu;
        if (index >= ShaderVertexStageInfo::MaxResources) throw std::runtime_error("vertex_buffer_index");
        const auto sharp_delta = static_cast<Address>(index) * 16u;
        if (sharp_delta > std::numeric_limits<Address>::max() - buffer_table) throw std::runtime_error("vertex_buffer_address_overflow");
        const auto sharp_address = buffer_table + sharp_delta;
        const auto& sharp_resource = containing_resource(capture, sharp_address, 16u);
        std::array<Word, 4> sharp{};
        std::memcpy(sharp.data(), sharp_resource.bytes.data() + (sharp_address - sharp_resource.address), sizeof(sharp));
        const auto base = (Address(sharp[0]) | (Address(sharp[1]) << 32u)) & 0xffffffffffffull;
        const auto stride = (sharp[1] >> 16u) & 0x3fffu;
        const auto records = sharp[2];
        if (stride == 0 || records == 0 || base == 0) throw std::runtime_error("vertex_descriptor_invalid");
        if (draw.first_vertex() > records || draw.count > records - draw.first_vertex()) throw std::runtime_error("vertex_draw_outside_descriptor");
        if (std::ranges::find(seen_indices, index) == seen_indices.end()) {
            seen_indices.push_back(index);
            unique_sharps.push_back(sharp);
        }
        auto& resource = result.info.resources[result.info.resourcesNum];
        resource.fields = sharp;
        auto& destination = result.info.resourcesDst[result.info.resourcesNum];
        destination.registerStart = semantic.hardware_mapping;
        destination.registersNum = semantic.size_in_elements;
        destination.attrId = semantic.semantic;
        destination.fetchIndex = (attrib >> 26u) & 1u;
        ++result.info.resourcesNum;
    }
    if (unique_sharps.size() != 2u) throw std::runtime_error("vertex_descriptor_pair_count");
    std::array<Word, 8> flat{};
    std::copy(unique_sharps[0].begin(), unique_sharps[0].end(), flat.begin());
    std::copy(unique_sharps[1].begin(), unique_sharps[1].end(), flat.begin() + 4);
    const auto plan = ps5::gpu::plan_vertex_range(flat, draw.count, draw.first_vertex(), ps5::gpu::FramePolicy::generic, buffer_table);
    if (require_payload) {
        std::vector<ps5::gpu::Snapshot> snapshots;
        snapshots.reserve(capture.resources.size());
        for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
        ps5::gpu::resource_range(plan.selected_address, plan.selected_bytes, snapshots);
    }
    result.selected_address = plan.selected_address;
    result.descriptor_ranges = 1;
    result.selected_ranges = 1;
    result.selected_bytes = plan.selected_bytes;
    return result;
}

ShaderFloatMode primitive_float_mode(const Resource& header, const CommandEvent& draw) {
    // observe_program matched a type-2 header, its relocated SH table and
    // the draw's 0xc8/0xc9 pair. AnyPS5 7251c7a8 ShaderRegistry::DecodeFloatMode
    // uses GS RSRC1 and bit 31 for this type, even for a Vertex request.
    using ps5::gpu::program_detail::read_field;
    constexpr Word resource = 0x08a;
    const auto size = header.bytes.size();
    if (size < 96 || header.bytes[90] != uint8_t(ps5::gpu::fragment_resource::Stage::primitive))
        throw std::runtime_error("invalid_primitive_header");
    const auto table = read_field(header, 32, 8) - header.address;
    const auto count = header.bytes[92];
    if (table < 96 || table > size || count > (size - table) / 8)
        throw std::runtime_error("invalid_vertex_shader_register_table");
    std::optional<Word> flags;
    for (unsigned i = 0; i < count; ++i) {
        const auto pos = table + 8*i;
        if (read_field(header, pos, 4) != resource) continue;
        if (flags) throw std::runtime_error("ambiguous_primitive_rsrc1");
        flags = read_field(header, pos+4, 4);
    }
    if (!flags) throw std::runtime_error("missing_primitive_rsrc1");
    const auto active = draw.get(0x2c00 + resource);
    if (!active) throw std::runtime_error("missing_draw_primitive_rsrc1");
    if (*active != *flags) throw std::runtime_error("mismatched_primitive_rsrc1");
    return {(*flags >> 12) & 0xffu, bool(*flags & (1u << 21)),
            bool(*flags & (1u << 23)), bool(*flags & (1u << 31))};
}

template <typename Range, typename Write>
void json_array(std::ostream& out, const Range& values, Write write) {
    out << '[';
    bool first = true;
    for (const auto& value : values) {
        if (!first) out << ',';
        first = false;
        write(value);
    }
    out << ']';
}

std::string sha256(std::span<const std::byte> bytes) {
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> digest{};
    if (bytes.size() > std::numeric_limits<CC_LONG>::max() ||
        !CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest.data()))
        throw std::runtime_error("cannot_hash_artifact");
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result;
    result.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

struct IndexedSelection {
    const indexed_request::IndexedPassBindings& pass;
    indexed_request::VertexRange vertices;
    Address segment;
    size_t ordinal;
};

void write_draw(std::ostream& out, const CommandEvent& draw) {
    out << R"(,"packet_word_offset":)" << draw.offset
        << R"(,"first_vertex":)" << draw.first_vertex() << R"(,"vertex_count":)" << draw.count;
}

void write_draw(std::ostream& out, const IndexedSelection& draw) {
    const auto& packet = draw.pass.index;
    out << R"(,"packet_word_offset":)" << draw.pass.draw
        << R"(,"index_address":)" << packet.address << R"(,"index_count":)" << packet.count
        << R"(,"first_index":)" << packet.first << R"(,"index_width":)" << packet.width
        << R"(,"base_vertex":)" << draw.vertices.base << R"(,"minimum_vertex":)" << draw.vertices.minimum
        << R"(,"maximum_vertex":)" << draw.vertices.maximum << R"(,"instance_count":)" << packet.instances
        << R"(,"segment_address":)" << draw.segment << R"(,"ordinal":)" << draw.ordinal;
}

void write_metadata(const char* path, const RecompileResult& result, const auto& draw,
                    const SubmissionCapture& capture, std::string_view capture_hash,
                    const ShaderBinary& binary) {
    const bool fragment = binary.stage == ShaderStage::Fragment;
    std::ofstream out(path, std::ios::trunc);
    const auto numbers = [&](const auto& values) {
        json_array(out, values, [&](auto value) { out << +value; });
    };
    out << R"({"version":2,"stage":")" << (fragment ? "fragment" : "vertex")
        << R"(","entry_point":"main","spirv_words":)" << result.spirv.size()
        << R"(,"capture_sha256":")" << capture_hash
        << R"(","spirv_sha256":")" << sha256(std::as_bytes(result.spirv.Words()))
        << R"(","guest_entry":)" << binary.codeAddress
        << R"(,"push_constant_offset_bytes":0)"
        << R"(,"draw":{"queue":)" << capture.queue_id
        << R"(,"sequence":)" << capture.sequence;
    write_draw(out, draw);
    out << '}';
    if constexpr (std::is_same_v<std::remove_cvref_t<decltype(draw)>, IndexedSelection>) {
        if (fragment) {
            const indexed_request::Registers regs{draw.pass};
            if (std::ranges::any_of(result.bindings,[](const auto& b) {
                    return b.binding==69 && b.imageShape==DescriptorImageShape::Image2DArray;
                })) {
                if (const auto sites=indexed_literals::prove(binary.code)) {
                    out << R"(,"indexed_sampler_sites":)";
                    numbers(*sites);
                }
            }
            out << R"(,"color_exports":{"shader_mask":)" << require_context(regs, 0x8f)
                << R"(,"target_mask":)" << require_context(regs, 0x8e)
                << R"(,"export_formats":)" << require_context(regs, 0x1c5) << '}';
        }
    }
    out << R"(,"runtime_abi_version":)" << result.runtimeAbiVersion
        << R"(,"bda_abi_version":)" << result.bdaAbiVersion
        << R"(,"runtime_image_count":)" << result.runtimeImageCount
        << R"(,"vertex_offset_sgpr":)" << result.vertexOffsetSgpr
        << R"(,"instance_offset_sgpr":)" << result.instanceOffsetSgpr
        << R"(,"memory_offset_dword":)" << result.memoryOffsetDword
        << R"(,"shader_data_dwords":)" << result.shaderDataDwords
        << R"(,"shader_data_user_words":)";
    numbers(result.shaderDataUserWords);
    out << R"(,"parameter_exports":)";
    numbers(result.parameterExports);
    out << R"(,"push_constants":)";
    json_array(out, result.pushConstants, [&](std::byte value) { out << std::to_integer<unsigned>(value); });
    out << R"(,"fragment_parameters":)";
    json_array(out, result.fragmentParameters, [&](const FragmentParameter& param) {
        out << R"({"location":)" << param.location << R"(,"source_location":)" << param.sourceLocation
            << R"(,"flat":)" << std::boolalpha << param.flat << R"(,"per_vertex":)" << param.perVertex
            << R"(,"custom":)" << param.custom << '}';
    });
    out << R"(,"vertex_inputs":)";
    json_array(out, result.vertexInputs, [&](const VertexInput& input) {
        out << R"({"location":)" << input.location << R"(,"components":)" << input.components
            << R"(,"fetch_index":)" << input.fetchIndex << R"(,"output_mask":)" << input.outputMask << '}';
    });
    out << R"(,"vertex_attributes":)";
    json_array(out, result.vertexAttributes, [&](const VertexAttribute& attr) {
        out << R"({"location":)" << attr.location << R"(,"components":)" << attr.components
            << R"(,"fetch_index":)" << attr.fetchIndex << R"(,"format_components":)" << attr.formatComponents
            << R"(,"guest_descriptor":)";
        numbers(attr.resource.fields);
        out << '}';
    });
    out << R"(,"bindings":)";
    json_array(out, result.bindings, [&](const DescriptorBinding& binding) {
        out << R"({"set":)" << binding.descriptorSet << R"(,"binding":)" << binding.binding
            << R"(,"kind":)" << static_cast<unsigned>(binding.kind)
            << R"(,"role":)" << static_cast<unsigned>(binding.role)
            << R"(,"count":)" << binding.count
            << R"(,"read_only":)" << std::boolalpha << binding.readOnly
            << R"(,"guest_descriptor":)";
        numbers(binding.guestDescriptor);
        if (binding.imageShape) out << R"(,"image_shape":)" << static_cast<unsigned>(*binding.imageShape);
        out << R"(,"image_samplers":)";
        numbers(binding.imageSamplers);
        const auto flags = [&](const ElementFlags& values) {
            out << '[';
            for (std::size_t i = 0; i < values.size(); ++i) {
                if (i != 0) out << ',';
                out << std::boolalpha << values[i];
            }
            out << ']';
        };
        out << R"(,"buffer_written":)";
        flags(binding.bufferWritten);
        out << R"(,"buffer_atomic":)";
        flags(binding.bufferAtomic);
        out << R"(,"buffer_read":)";
        flags(binding.bufferRead);
        out << R"(,"buffer_extent":)";
        numbers(binding.bufferExtent);
        out << R"(,"buffer_read_bound":)";
        numbers(binding.bufferReadBound);
        out << '}';
    });
    out << R"(,"specialization":)";
    json_array(out, result.specialization, [&](const PipelineSpecializationConstant& entry) {
        out << R"({"id":)" << entry.id << R"(,"value":)" << entry.value << '}';
    });
    out << "}\n";
    out.close();
    if (!out) throw std::runtime_error("cannot_write_vertex_metadata");
}

bool same_path(const char* lhs, const char* rhs) {
    namespace fs = std::filesystem;
    if (!lhs || !rhs) return false;
    return fs::weakly_canonical(lhs) == fs::weakly_canonical(rhs) ||
           (fs::exists(lhs) && fs::exists(rhs) && fs::equivalent(lhs, rhs));
}

void write_module(const char* output, const RecompileResult& result) {
    const auto words = result.spirv.Words();
    if (words.size() < 5 || words[0] != 0x07230203u) throw std::runtime_error("invalid_spirv_header");
    if (output != nullptr) {
        std::ofstream artifact(output, std::ios::binary | std::ios::trunc);
        artifact.write(reinterpret_cast<const char*>(words.data()), words.size_bytes());
        artifact.close();
        if (!artifact) throw std::runtime_error("cannot_write_spirv");
    }
}

ShaderBinary shader_binary(const ProgramObservation& program, ShaderStage stage, std::span<const Word> words) {
    const auto offset = program.entry - program.code;
    if (offset % sizeof(Word) || offset / sizeof(Word) >= words.size())
        throw std::runtime_error("program_entry_alignment");
    return {stage, program.entry, words.subspan(offset / sizeof(Word)), program.header,
            std::as_bytes(std::span{program.header_resource->bytes})};
}

struct PairPrograms {
    const ProgramObservation& vertex;
    const ProgramObservation& fragment;
    const std::vector<Word> vertex_code, fragment_code, vertex_users, fragment_users;
    const std::array<LinkedProgram, 2> linked;

    PairPrograms(const ProgramObservation& vertex, const ProgramObservation& fragment, const CommandEvent& draw)
        : vertex(vertex), fragment(fragment), vertex_code(words_from(*vertex.code_resource)),
          fragment_code(words_from(*fragment.code_resource)),
          vertex_users(user_words(draw, 0x08cu, require_user_count(draw, 0x08bu))),
          fragment_users(user_words(draw, 0x00cu, require_user_count(draw, 0x00bu))),
          linked{LinkedProgram{ProgramRole::Main, shader_binary(vertex, ShaderStage::Vertex, vertex_code), 0x08cu, 8u, vertex_users},
                 LinkedProgram{ProgramRole::Fragment, shader_binary(fragment, ShaderStage::Fragment, fragment_code), 0x00cu, 0u, fragment_users}} {}
};

RecompileRequest vertex_request(const PairPrograms& programs, const CommandEvent& draw,
                                const ShaderVertexStageInfo& vertex, MemoryRegionView memory) {
    const GraphicsCompileContext graphics{8u, programs.linked, std::nullopt, std::nullopt,
        GraphicsDrawParameters{0u, 0u, 0u, 1u}, std::nullopt, false};
    const GuestContext context{(require_context(draw, 0x2d5u) & 0x00400000u) ? 32u : 64u,
        8u, programs.vertex_users, std::nullopt, std::nullopt, vertex, memory,
        primitive_float_mode(*programs.vertex.header_resource, draw), {}, {}};
    return {programs.linked[0].binary, context, Target(), {0u, 0u, 0u, 124u}, graphics, false};
}

RecompileRequest fragment_request(const PairPrograms& programs, const CommandEvent& draw, MemoryRegionView memory) {
    validate_vertex_route(draw);
    auto pixel = decode_pixel_context(draw, header_input_count(*programs.fragment.header_resource));
    pixel.targetExportMapping = export_mappings(draw);
    const GraphicsCompileContext graphics{0u, programs.linked, std::nullopt, std::nullopt,
        GraphicsDrawParameters{0u, draw.count, 0u, 1u}, std::nullopt, false};
    const GuestContext context{pixel.wave32 ? 32u : 64u, 0u, programs.fragment_users,
        std::nullopt, pixel, std::nullopt, memory,
        fragment_float_mode(*programs.fragment.header_resource), {}, {}};
    return {programs.linked[1].binary, context, Target(), {0u, 0u, 0u, 128u}, graphics, false};
}

std::vector<std::uint64_t> stage_key(const RecompileRequest& request) {
    std::vector<std::uint64_t> key;
    RecompileCacheKey::BuildInterface(request, key);
    const auto append = [&](const auto& words) {
        key.push_back(words.size());
        key.insert(key.end(), words.begin(), words.end());
    };
    // Guest code/header addresses identify immutable, verified spans within this capture.
    // This pinned plain Vertex/Fragment route consumes the active stage's users.
    // The compiler's linked-program list is serialized for diagnostics. The frame
    // manifest binds both stage keys separately and validates the varying linkage.
    key.insert(key.end(), {request.shader.codeAddress, request.shader.headerAddress,
        request.layout.descriptorSet, request.layout.firstBinding,
        request.layout.pushConstantOffsetBytes, request.layout.pushConstantSizeBytes});
    const auto& graphics = *request.graphics;
    key.push_back(graphics.firstUserSgpr);
    const auto role = request.shader.stage == ShaderStage::Vertex ? ProgramRole::Main : ProgramRole::Fragment;
    const auto stage = std::ranges::find(graphics.linkedPrograms, role, &LinkedProgram::role);
    if (stage == graphics.linkedPrograms.end() || stage->binary.codeAddress != request.shader.codeAddress ||
        stage->binary.headerAddress != request.shader.headerAddress ||
        !std::ranges::equal(stage->userData, request.context.userData))
        throw std::runtime_error("active_stage_link_mismatch");
    key.insert(key.end(), {static_cast<std::uint64_t>(role), stage->userDataBaseRegister, stage->firstUserSgpr});
    append(stage->userData);
    if (const auto& vertex = request.context.vertex)
        for (std::size_t i = 0; i < vertex->resourcesNum; ++i)
            append(vertex->resources[i].fields);
    if (const auto& pixel = request.context.pixel) {
        append(pixel->targetExportMapping);
        for (auto packing : pixel->targetExportPacking) key.push_back(static_cast<std::uint64_t>(packing));
        key.insert(key.end(), {pixel->dualSourceBlend, static_cast<std::uint64_t>(pixel->rasterPrimitive),
            pixel->layerExported, pixel->reversedBlend});
    }
    return key;
}

struct StageExport {
    std::optional<RecompileResult> result;
    std::string module;
    std::string error;
    std::string request_sha256;
    std::string module_sha256;
};

void json_string(std::ostream& out, std::string_view value) {
    constexpr std::string_view hex = "0123456789abcdef";
    out << '"';
    for (unsigned char ch : value) {
        if (ch == '"' || ch == '\\') out << '\\' << ch;
        else if (ch < 32 || ch >= 127) out << "\\u00" << hex[ch >> 4] << hex[ch & 15];
        else out << ch;
    }
    out << '"';
}

void write_dependency(std::ostream& out, std::string_view stage, const Error& error) {
    out << R"({"stage":)";
    json_string(out, stage);
    out << R"(,"reason":)";
    json_string(out, error.reason);
    if (error.operation) out << R"(,"operand":)" << *error.operation;
    out << R"(,"guest_address":)" << error.address << R"(,"bytes":)" << error.bytes << '}';
}

bool report_buffer_dependencies(std::ostream& out, const RecompileResult& result,
                                std::string_view stage, std::span<const ps5::gpu::Snapshot> snapshots) {
    bool missing = false;
    for (const auto& binding : result.bindings) {
        if (binding.role != DescriptorRole::GuestBuffers) continue;
        const auto add = [&](const Error& e) {
            if (missing) out << ',';
            write_dependency(out, stage, e);
            missing = true;
        };
        for (std::size_t i = 0; i < binding.bufferRead.size(); ++i) {
            if (!binding.bufferRead[i]) continue;
            if (i >= binding.bufferReadBound.size() || (i + 1) * 4 > binding.guestDescriptor.size()) {
                add(Error{"unresolved_buffer_descriptor", 0});
                continue;
            }
            const auto* words = binding.guestDescriptor.data() + 4 * i;
            const auto address = Address(words[0]) | (Address(words[1] & 0xffff) << 32);
            const auto size = binding.bufferReadBound[i];
            if (!size) {
                add(Error{"unbounded_buffer_read", 0, address});
                continue;
            }
            try {
                ps5::gpu::resource_range(address, size, snapshots);
            } catch (const Error& e) {
                add(e);
            }
        }
    }
    return missing;
}

int run_frame(const char* path, const std::filesystem::path& directory) {
    const auto bytes = read_file(path);
    const auto capture = ps5::gpu::decode_submission(bytes);
    const auto capture_hash = sha256(std::as_bytes(std::span{bytes}));
    std::vector<ps5::gpu::Snapshot> snapshots;
    std::vector<MemoryRegion> memory;
    for (const auto& resource : capture.resources) {
        snapshots.push_back({resource.address, resource.bytes});
        memory.push_back({resource.address, std::as_bytes(std::span{resource.bytes})});
    }
    const auto frame = ps5::gpu::CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
        capture.commands.address, ps5::gpu::FramePolicy::generic);
    if (!std::filesystem::create_directory(directory))
        throw std::runtime_error("frame_output_directory_exists");
    std::ofstream manifest(directory / "frame.json");
    if (!manifest) throw std::runtime_error("cannot_write_frame_manifest");
    manifest << R"({"version":1,"compiler_revision":"7251c7a862859da6026950850db2287ae027ba14")"
        << R"(,"spirv_target":"vulkan1.1","capture_sha256":")" << capture_hash
        << R"(","origin":)" << static_cast<Word>(capture.origin)
        << R"(,"queue":)" << capture.queue_id << R"(,"sequence":)" << capture.sequence
        << R"(,"submit_pc":)" << capture.submit_pc << R"(,"draws":[)";
    std::map<std::vector<std::uint64_t>, StageExport> stages;
    std::size_t draws = 0, pairs = 0, available = 0, missing_inputs = 0;
    std::map<std::string, SharedSpirv> modules;
    const bool trace_reads = std::getenv("APS5_SRT_DEBUG") != nullptr;
    const auto export_stage = [&](std::ostream& out, std::string_view stage,
                                  const RecompileRequest& request, const CommandEvent& draw) {
        auto key = stage_key(request);
        auto [it, inserted] = stages.try_emplace(std::move(key));
        auto& record = it->second;
        if (inserted) {
            record.request_sha256 = sha256(std::as_bytes(std::span{it->first}));
            if (trace_reads)
                std::fprintf(stderr, "ordered_frame_compile packet_word_offset=%zu stage=%.*s\n",
                             draw.offset, int(stage.size()), stage.data());
            try {
                record.result = Recompile(request);
                if (record.result->poisonedSrtReads || record.result->imageTableFaults)
                    throw std::runtime_error("compiler_reported_unresolved_descriptor_reads");
            } catch (const std::exception& e) {
                record.result.reset();
                const std::string_view text(e.what());
                record.error = text.substr(0, std::min(text.find("\nRecompileRequest:"), std::size_t{2048}));
            }
            if (record.result) {
                record.module_sha256 = sha256(std::as_bytes(record.result->spirv.Words()));
                record.module = record.module_sha256 + ".spv";
                auto [module, new_module] = modules.try_emplace(record.module_sha256, record.result->spirv);
                if (module->second != record.result->spirv)
                    throw std::runtime_error("ambiguous_spirv_digest");
                if (new_module) write_module((directory / record.module).c_str(), *record.result);
            }
        }

        out << R"({"guest_entry":)" << request.shader.codeAddress
            << R"(,"request_sha256":")" << record.request_sha256 << '"';
        if (record.result) {
            const auto reflection = std::to_string(draw.offset) + '-' + std::string(stage) + ".json";
            write_metadata((directory / reflection).c_str(), *record.result, draw, capture,
                           capture_hash, request.shader);
            out << R"(,"module":")" << record.module << R"(","module_sha256":")" << record.module_sha256
                << R"(","reflection":")" << reflection << '"';
        } else {
            out << R"(,"error":)";
            json_string(out, record.error);
        }
        out << '}';
        return &record;
    };

    for (const auto& event : frame.events) {
        const auto* draw = std::get_if<CommandEvent>(&event);
        if (!draw || draw->kind != ps5::gpu::CommandKind::draw) continue;
        if (draws++) manifest << ',';
        manifest << "\n" << R"({"ordinal":)" << draws << R"(,"packet_word_offset":)" << draw->offset
            << R"(,"vertex_count":)" << draw->count << R"(,"first_vertex":)" << draw->first_vertex();
        std::string_view step = "vertex_program";
        std::ostringstream dependencies;
        bool missing = false, paired = false;
        const auto dependency = [&](std::string_view stage, const Error& e) {
            if (missing) dependencies << ',';
            write_dependency(dependencies, stage, e);
            missing = true;
        };
        try {
            const auto vertex_program = observe_program(capture, *draw, true);
            manifest << R"(,"vertex_guest_entry":)" << vertex_program.entry;
            step = "fragment_program";
            const auto fragment_program = observe_program(capture, *draw, false);
            manifest << R"(,"fragment_guest_entry":)" << fragment_program.entry;
            step = "linked_programs";
            const PairPrograms programs(vertex_program, fragment_program, *draw);
            step = "vertex_inputs";
            const auto vertex = decode_vertex(capture, *draw, vertex_program, false);
            try {
                ps5::gpu::resource_range(vertex.selected_address, vertex.selected_bytes, snapshots);
            } catch (const Error& e) {
                dependency("vertex_payload", e);
            }
            step = "vertex_request";
            const auto vs_request = vertex_request(programs, *draw, vertex.info, memory);
            step = "fragment_request";
            const auto ps_request = fragment_request(programs, *draw, memory);
            step = "export";
            manifest << R"(,"vertex":)";
            const auto* vs = export_stage(manifest, "vertex", vs_request, *draw);
            manifest << R"(,"fragment":)";
            const auto* ps = export_stage(manifest, "fragment", ps_request, *draw);
            paired = vs->result.has_value() && ps->result.has_value();
            pairs += paired;
            if (paired) {
                const auto identity = capture_hash + vs->request_sha256 + ps->request_sha256;
                const auto pair = sha256(std::as_bytes(std::span{identity}));
                manifest << R"(,"pair_id":")" << pair
                    << R"(","metal_translation_manifest":"metal/)" << pair << ".json\"";
                for (const auto& input : ps->result->fragmentParameters) {
                    if (std::ranges::find(vs->result->parameterExports, input.sourceLocation) ==
                        vs->result->parameterExports.end())
                        dependency("linkage", Error{"missing_vertex_parameter_export", draw->offset,
                                                     0, 0, "linkage", input.sourceLocation});
                }
            }
            const auto check_bindings = [&](const RecompileResult* result, std::string_view stage) {
                if (!result) return;
                std::ostringstream ranges;
                if (report_buffer_dependencies(ranges, *result, stage, snapshots)) {
                    if (missing) dependencies << ',';
                    dependencies << ranges.str();
                    missing = true;
                }
            };
            check_bindings(vs->result ? &*vs->result : nullptr, "vertex_static_buffer");
            check_bindings(ps->result ? &*ps->result : nullptr, "fragment_static_buffer");
        } catch (const Error& e) {
            dependency(step, e);
        } catch (const std::exception& e) {
            if (step == "export") throw;
            dependency(step, Error{e.what(), draw->offset});
        }
        if (missing) ++missing_inputs;
        available += paired && !missing;
        manifest << R"(,"status":")" << (!paired ? "unavailable" : missing ? "blocked_inputs" : "available")
            << R"(","missing_or_unsupported_inputs":[)" << dependencies.str() << "]}";
    }
    manifest << "\n" << R"(],"draw_count":)" << draws << R"(,"compiled_pairs":)" << pairs
        << R"(,"available_pairs":)" << available << R"(,"unique_modules":)" << modules.size()
        << R"(,"stage_compile_attempts":)" << stages.size()
        << R"(,"draws_with_input_diagnostics":)" << missing_inputs
        << R"(,"rendered":false,"presented":false})" << '\n';
    manifest.close();
    if (!manifest) throw std::runtime_error("cannot_write_frame_manifest");
    std::printf("mode=ordered_frame draws=%zu compiled_pairs=%zu stage_compile_attempts=%zu draws_with_input_diagnostics=%zu\n",
                draws, pairs, stages.size(), missing_inputs);
    return draws && available == draws ? 0 : 3;
}

auto compile_indexed(const RecompileRequest& request) {
    if (request.shader.stage == ShaderStage::Vertex)
        check_vertex_launch(request);
    RequestMemoryView bounded(request.context.memory);
    const auto runtime = bounded.MakeRuntime(request.context.userData, request.shader.codeAddress);
    if (!runtime.readMemory || !runtime.accessible)
        throw std::runtime_error("bounded_runtime_callbacks_missing");
    const auto resources = CaptureResources(request, runtime);
    if (!resources) throw std::runtime_error("indexed_capture_failed");
    auto result = Recompile(request, *resources);
    if (!result || result->poisonedSrtReads || result->imageTableFaults)
        throw std::runtime_error("compiler_reported_unresolved_descriptor_reads");
    if (request.shader.stage == ShaderStage::Vertex) {
        // FoldDrawOffsets must not change the already proved fetch interval.
        for (auto sgpr : {result->vertexOffsetSgpr, result->instanceOffsetSgpr}) {
            if (sgpr < 0) continue;
            const auto slot = Word(sgpr) - request.context.userDataBaseRegister;
            if (slot >= request.context.userData.size() || request.context.userData[slot])
                throw std::runtime_error("unsupported_indexed_shader_offset");
        }
    }
    return result;
}

int run_indexed(const char* path, std::string_view selector, const std::filesystem::path& directory, const char* context, const char* terminal) {
    using namespace ps5::runtime::live_profile;
    size_t ordinal = 0;
    const auto end = selector.data() + selector.size();
    const auto parsed = std::from_chars(selector.data(), end, ordinal);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::runtime_error("invalid_indexed_ordinal");
    const auto bytes = read_file(path);
    const auto capture = ps5::gpu::decode_submission(bytes);
    const auto pass = [&]() -> IndexedPassBindings {
        // Only the verified window carries immutable display registers.
        // A bare PS5S has no registered display or inventory authority.
        if (context) return decode_indexed_context(capture,ordinal,read_file(context));
        std::optional<IndexedCommandChain> chain;
        if (terminal) {
            const auto data = read_file(terminal);
            std::array<uint32_t,14> link{};
            if (data.size()!=sizeof(link)) throw std::runtime_error("invalid_indexed_compiler_tail");
            std::memcpy(link.data(),data.data(),sizeof(link));
            chain.emplace(IndexedCommandChain::compiler_tail(capture.commands,link));
        }
        const auto plan = chain ? scoped_detail::scan_indexed(capture,false,nullptr,&*chain)
                                : plan_scoped_indexed(capture);
        if (plan.handle || plan.offscreen_draw || ordinal >= plan.draws.size())
            throw std::runtime_error("unsupported_indexed_selection");
        // Even draw zero must use a valid continuation. Reproduce launch
        // bindings from the same register tables, without fetching compute
        // payloads that can be retained exclusively in the live inventory.
        if (!plan.dispatches.empty()) {
            auto evidence = [&](auto pair) {
                const auto entry = (Address(pair[3] & 255) << 40) | (Address(pair[1]) << 8);
                if (!entry || pair[3] > 255 || (chain && chain->overlaps(entry,4)))
                    throw std::runtime_error("invalid_indexed_compute_program");
                return std::array<Word,scoped_extra_words>{};
            };
            for (const auto& state : capture_indexed_compute(capture,plan.dispatches,evidence)) {
                auto check = [&](const auto& operands) {
                    for (const auto& range : operands)
                        if (chain && chain->overlaps(range.address,range.bytes))
                            throw Error{"indexed_segment_input_alias",state.offset};
                };
                if (state.resource2 == copy_resource2)
                    check(scoped_detail::indexed_copy_operands(state));
                else if (state.resource2 == block_move_resource2)
                    check(block_move_layout(capture.commands.words,state).buffers);
            }
        }
        std::vector<IndexedPassBindings> passes;
        scoped_indexed_draws(capture, 0, 0, 0, 0, 0, nullptr, plan.dispatches, nullptr, &passes);
        if (!std::ranges::equal(plan.draws, passes, {}, std::identity{}, &IndexedPassBindings::draw))
            throw std::runtime_error("indexed_plan_mismatch");
        return passes[ordinal];
    }();
    indexed_request::with_requests(capture, pass, [&](const auto& vs, const auto& ps, auto vertices) {
        const auto vertex = compile_indexed(vs);
        const auto fragment = compile_indexed(ps);
        const auto hash = sha256(std::as_bytes(std::span{bytes}));
        const IndexedSelection draw{pass, vertices, capture.commands.address, ordinal};
        if (!std::filesystem::create_directory(directory))
            throw std::runtime_error("indexed_output_directory_exists");
        write_module((directory / "vertex.spv").c_str(), *vertex);
        write_metadata((directory / "vertex.json").c_str(), *vertex, draw, capture, hash, vs.shader);
        write_module((directory / "fragment.spv").c_str(), *fragment);
        write_metadata((directory / "fragment.json").c_str(), *fragment, draw, capture, hash, ps.shader);
    },context!=nullptr);
    // This tool exits after one pair. Complete queued writes before a
    // subsequent process attempts to verify the warm cache, if enabled.
    ShaderDiskCache::Flush();
    return 0;
}

int run_control(const char* path, bool compile_mode, const char* output, const char* metadata, const char* pair_dir) {
    if (same_path(path, output) || same_path(path, metadata) || same_path(output, metadata))
        throw std::runtime_error("artifact_paths_must_be_distinct");
    const auto bytes = read_file(path);
    const auto capture = ps5::gpu::decode_submission(bytes);
    ps5::gpu::validate_submission(capture);
    std::vector<ps5::gpu::Snapshot> snapshots;
    snapshots.reserve(capture.resources.size());
    for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
    ps5::gpu::CommandReducer reducer;
    const auto frame = reducer.reduce_frame({capture.commands.words, snapshots}, capture.commands.address, ps5::gpu::FramePolicy::generic);
    const CommandEvent* first = nullptr;
    for (const auto& event : frame.events) {
        if (const auto* draw = std::get_if<CommandEvent>(&event); draw != nullptr && draw->kind == ps5::gpu::CommandKind::draw) {
            first = draw;
            break;
        }
    }
    if (first == nullptr) throw std::runtime_error("no_first_draw");
    const auto primitive = observe_program(capture, *first, true);
    const auto fragment = observe_program(capture, *first, false);
    const auto vertex = decode_vertex(capture, *first, primitive);
    std::vector<MemoryRegion> memory;
    memory.reserve(capture.resources.size());
    for (const auto& resource : capture.resources) memory.push_back({resource.address, std::as_bytes(std::span{resource.bytes})});
    RequestMemoryView bounded(memory);
    const PairPrograms programs(primitive, fragment, *first);
    const auto request = vertex_request(programs, *first, vertex.info, memory);
    const auto& context = request.context;
    const auto runtime = bounded.MakeRuntime(request.context.userData, request.shader.codeAddress);
    if (runtime.readMemory == nullptr || runtime.accessible == nullptr) throw std::runtime_error("bounded_runtime_callbacks_missing");
    if (!compile_mode) {
        std::printf("mode=vertex_metadata_only stage=vertex request_ready=1 linked_programs=%zu wave=%u first_user_sgpr=%u vertex_resources=%u descriptor_ranges=%zu selected_ranges=%zu selected_bytes=%zu memory_regions=%zu compile_invoked=0\n", programs.linked.size(), context.waveSize, context.userDataBaseRegister, vertex.info.resourcesNum, vertex.descriptor_ranges, vertex.selected_ranges, vertex.selected_bytes, memory.size());
        return 0;
    }
    try {
        const auto result = Recompile(request);
        const auto capture_hash = metadata || pair_dir ? sha256(std::as_bytes(std::span{bytes})) : std::string{};
        if (pair_dir != nullptr) {
            namespace fs = std::filesystem;
            const fs::path dir(pair_dir);
            const auto vertex_spv = (dir / "vertex.spv").string();
            const auto vertex_json = (dir / "vertex.json").string();
            const auto fragment_spv = (dir / "fragment.spv").string();
            const auto fragment_json = (dir / "fragment.json").string();
            if (fs::exists(dir)) throw std::runtime_error("pair_output_directory_exists");
            const auto pixel_result = Recompile(fragment_request(programs, *first, memory));
            if (!fs::create_directory(dir)) throw std::runtime_error("cannot_create_pair_output_directory");
            write_module(vertex_spv.c_str(), result);
            write_metadata(vertex_json.c_str(), result, *first, capture, capture_hash, programs.linked[0].binary);
            write_module(fragment_spv.c_str(), pixel_result);
            write_metadata(fragment_json.c_str(), pixel_result, *first, capture, capture_hash, programs.linked[1].binary);
            std::printf("mode=pair stage=fragment compile_success=1 spirv_words=%zu bindings=%zu push_bytes=%zu\n",
                        pixel_result.spirv.size(), pixel_result.bindings.size(), pixel_result.pushConstants.size());
        } else {
            write_module(output, result);
            if (metadata != nullptr) write_metadata(metadata, result, *first, capture, capture_hash, programs.linked[0].binary);
        }
        std::printf("mode=vertex_compile stage=vertex compile_success=1 spirv_words=%zu vertex_inputs=%zu bindings=%zu specialization=%zu push_bytes=%zu physical_storage=%u runtime_images=%u bda_abi=%u\n", result.spirv.Words().size(), result.vertexInputs.size(), result.bindings.size(), result.specialization.size(), result.pushConstants.size(), result.bdaAbiVersion != 0u, result.runtimeImageCount, result.bdaAbiVersion);
    } catch (const std::exception& error) {
        std::string_view text(error.what());
        const auto category = text.find("memory") != std::string_view::npos || text.find("read") != std::string_view::npos ? "memory" : text.find("unsupported") != std::string_view::npos ? "unsupported" : text.find("SPIR") != std::string_view::npos ? "spirv" : "compiler";
        std::fprintf(stderr, "vertex_compile_error=%s\n", error.what());
        std::printf("mode=vertex_compile stage=vertex compile_success=0 reason=%s\n", category);
        return 3;
    }
    return 0;
}

} // namespace

#ifndef FIRST_DRAW_REQUEST_TEST
int main(int argc, char** argv) {
    const bool window = argc == 6 && std::string_view(argv[1]) == "--indexed-window";
    const bool tail = argc == 6 && std::string_view(argv[1]) == "--indexed-tail";
    const bool indexed = tail || (argc == 5 && std::string_view(argv[1]) == "--indexed-pair");
    const bool frame_mode = argc == 4 && std::string_view(argv[1]) == "--frame";
    const bool pair_mode = argc == 4 && std::string_view(argv[1]) == "--pair";
    const bool compile_mode = pair_mode || (argc >= 3 && argc <= 5) && std::string_view(argv[1]) == "--compile";
    const char* path = window || indexed || compile_mode || frame_mode ? argv[2] : argc == 2 ? argv[1] : nullptr;
    if (path == nullptr) {
        std::fprintf(stderr, "usage: first_draw --indexed-tail CAPTURE.ps5s ORDINAL NEW_DIRECTORY LINK | first_draw --indexed-window CAPTURE.ps5s ORDINAL NEW_DIRECTORY CONTEXT | first_draw CAPTURE.ps5s | first_draw --compile CAPTURE.ps5s [OUTPUT.spv [METADATA.json]] | first_draw --pair CAPTURE.ps5s NEW_DIRECTORY | first_draw --indexed-pair CAPTURE.ps5s ORDINAL NEW_DIRECTORY | first_draw --frame CAPTURE.ps5s NEW_DIRECTORY\n");
        return 2;
    }
    try {
        if (window || indexed) return run_indexed(path, argv[3], argv[4], window ? argv[5] : nullptr, tail ? argv[5] : nullptr);
        if (frame_mode) return run_frame(path, argv[3]);
        return run_control(path, compile_mode, compile_mode && !pair_mode && argc >= 4 ? argv[3] : nullptr,
                           compile_mode && argc == 5 ? argv[4] : nullptr, pair_mode ? argv[3] : nullptr);
    } catch (const Error& error) {
        std::fprintf(stderr, "capture_error=%s offset=%zu\n", error.reason, error.offset);
        return 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "vertex_control_error=%s\n", error.what());
        return 1;
    }
}
#endif
