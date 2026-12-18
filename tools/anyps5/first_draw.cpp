#include "capture_request.hpp"

#include "SceShaders.hpp"
#include "prx/libSceAgc/Shader/include/ShaderConstants.hpp"
#include "gpu/vertex_range.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <cstring>
#include <filesystem>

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
};

const Resource& containing_resource(const SubmissionCapture& capture, Address address, std::size_t bytes) {
    for (const auto& resource : capture.resources) {
        if (address < resource.address) continue;
        const auto offset = address - resource.address;
        if (offset <= resource.bytes.size() && bytes <= resource.bytes.size() - offset) return resource;
    }
    throw std::runtime_error("vertex_range_not_owned");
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

VertexSummary decode_vertex(const SubmissionCapture& capture, const CommandEvent& draw, const ProgramObservation& primitive) {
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
        containing_resource(capture, attrib_address, sizeof(Word));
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
    std::vector<ps5::gpu::Snapshot> snapshots;
    snapshots.reserve(capture.resources.size());
    for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
    const auto plan = ps5::gpu::plan_vertex_range(flat, draw.count, draw.first_vertex(), ps5::gpu::FramePolicy::generic, buffer_table);
    ps5::gpu::resource_range(plan.selected_address, plan.selected_bytes, snapshots);
    result.descriptor_ranges = 1;
    result.selected_ranges = 1;
    result.selected_bytes = plan.selected_bytes;
    return result;
}

std::optional<ShaderFloatMode> primitive_float_mode(const Resource& header) {
    if (header.bytes.size() < 96u) return std::nullopt;
    const auto read = [&](std::size_t offset) {
        Word value = 0;
        for (unsigned byte = 0; byte < sizeof(Word); ++byte) value |= Word(header.bytes[offset + byte]) << (8u * byte);
        return value;
    };
    const auto table = Address(read(32u)) | (Address(read(36u)) << 32u);
    const auto count = header.bytes[92u];
    if (!table) return std::nullopt;
    if (count > 64u || table < header.address || table - header.address > header.bytes.size() || count > (header.bytes.size() - static_cast<std::size_t>(table - header.address)) / 8u)
        throw std::runtime_error("invalid_vertex_shader_register_table");
    for (std::size_t i = 0; i < count; ++i) {
        const auto position = static_cast<std::size_t>(table - header.address) + i * 8u;
        if (read(position) != 0x00au) continue;
        const auto value = read(position + 4u);
        return ShaderFloatMode{(value >> 12u) & 0xffu, ((value >> 21u) & 1u) != 0u, ((value >> 23u) & 1u) != 0u, ((value >> 31u) & 1u) != 0u};
    }
    return std::nullopt;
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

void write_metadata(const char* path, const RecompileResult& result, const CommandEvent& draw,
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
        << R"(,"sequence":)" << capture.sequence
        << R"(,"packet_word_offset":)" << draw.offset
        << R"(,"first_vertex":)" << draw.first_vertex() << R"(,"vertex_count":)" << draw.count
        << R"(},"runtime_abi_version":)" << result.runtimeAbiVersion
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
    const auto primitive_code = words_from(*primitive.code_resource);
    const auto fragment_code = words_from(*fragment.code_resource);
    const auto primitive_offset = primitive.entry - primitive.code;
    const auto fragment_offset = fragment.entry - fragment.code;
    if ((primitive_offset | fragment_offset) % sizeof(Word) != 0u) throw std::runtime_error("program_entry_alignment");
    const ShaderBinary primitive_binary{ShaderStage::Vertex, primitive.entry, std::span<const Word>(primitive_code).subspan(primitive_offset / sizeof(Word)), primitive.header, std::as_bytes(std::span{primitive.header_resource->bytes})};
    const ShaderBinary fragment_binary{ShaderStage::Fragment, fragment.entry, std::span<const Word>(fragment_code).subspan(fragment_offset / sizeof(Word)), fragment.header, std::as_bytes(std::span{fragment.header_resource->bytes})};
    const auto primitive_users = user_words(*first, 0x08cu, require_user_count(*first, 0x08bu));
    const auto fragment_users = user_words(*first, 0x00cu, require_user_count(*first, 0x00bu));
    const std::array<LinkedProgram, 2> linked{
        LinkedProgram{ProgramRole::Main, primitive_binary, 0x08cu, 8u, primitive_users},
        LinkedProgram{ProgramRole::Fragment, fragment_binary, 0x00cu, 0u, fragment_users},
    };
    const GraphicsCompileContext graphics{8u, linked, std::nullopt, std::nullopt, GraphicsDrawParameters{0u, 0u, 0u, 1u}, std::nullopt, false};
    const GuestContext context{(require_context(*first, 0x2d5u) & 0x00400000u) != 0u ? 32u : 64u, 8u, primitive_users, std::nullopt, std::nullopt, vertex.info, memory, primitive_float_mode(*primitive.header_resource), {}, {}};
    const RecompileRequest request{primitive_binary, context, Target(), {0u, 0u, 0u, 124u}, graphics, false};
    const auto runtime = bounded.MakeRuntime(request.context.userData, request.shader.codeAddress);
    if (runtime.readMemory == nullptr || runtime.accessible == nullptr) throw std::runtime_error("bounded_runtime_callbacks_missing");
    if (!compile_mode) {
        std::printf("mode=vertex_metadata_only stage=vertex request_ready=1 linked_programs=%zu wave=%u first_user_sgpr=%u vertex_resources=%u descriptor_ranges=%zu selected_ranges=%zu selected_bytes=%zu memory_regions=%zu compile_invoked=0\n", linked.size(), context.waveSize, context.userDataBaseRegister, vertex.info.resourcesNum, vertex.descriptor_ranges, vertex.selected_ranges, vertex.selected_bytes, memory.size());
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
            validate_vertex_route(*first);
            auto pixel = decode_pixel_context(*first, header_input_count(*fragment.header_resource));
            pixel.targetExportMapping = export_mappings(*first);
            const GraphicsCompileContext fragment_graphics{0u, linked, std::nullopt, std::nullopt,
                GraphicsDrawParameters{0u, first->count, 0u, 1u}, std::nullopt, false};
            const GuestContext fragment_context{pixel.wave32 ? 32u : 64u, 0u, fragment_users,
                std::nullopt, pixel, std::nullopt, memory, fragment_float_mode(*fragment.header_resource), {}, {}};
            const RecompileRequest fragment_request{fragment_binary, fragment_context, Target(),
                {0u, 0u, 0u, 128u}, fragment_graphics, false};
            const auto pixel_result = Recompile(fragment_request);
            if (!fs::create_directory(dir)) throw std::runtime_error("cannot_create_pair_output_directory");
            write_module(vertex_spv.c_str(), result);
            write_metadata(vertex_json.c_str(), result, *first, capture, capture_hash, primitive_binary);
            write_module(fragment_spv.c_str(), pixel_result);
            write_metadata(fragment_json.c_str(), pixel_result, *first, capture, capture_hash, fragment_binary);
            std::printf("mode=pair stage=fragment compile_success=1 spirv_words=%zu bindings=%zu push_bytes=%zu\n",
                        pixel_result.spirv.size(), pixel_result.bindings.size(), pixel_result.pushConstants.size());
        } else {
            write_module(output, result);
            if (metadata != nullptr) write_metadata(metadata, result, *first, capture, capture_hash, primitive_binary);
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

int main(int argc, char** argv) {
    const bool pair_mode = argc == 4 && std::string_view(argv[1]) == "--pair";
    const bool compile_mode = pair_mode || (argc >= 3 && argc <= 5) && std::string_view(argv[1]) == "--compile";
    const char* path = compile_mode ? argv[2] : argc == 2 ? argv[1] : nullptr;
    if (path == nullptr) {
        std::fprintf(stderr, "usage: first_draw CAPTURE.ps5s | first_draw --compile CAPTURE.ps5s [OUTPUT.spv [METADATA.json]] | first_draw --pair CAPTURE.ps5s NEW_DIRECTORY\n");
        return 2;
    }
    try {
        return run_control(path, compile_mode, compile_mode && !pair_mode && argc >= 4 ? argv[3] : nullptr,
                           compile_mode && argc == 5 ? argv[4] : nullptr, pair_mode ? argv[3] : nullptr);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "vertex_control_error=%s\n", error.what());
        return 1;
    }
}
