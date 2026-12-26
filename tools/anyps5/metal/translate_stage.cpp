#include "compute_views.hpp"
#include "data_bytes.hpp"
#include "mesh_stage.hpp"
#include "vertex_vote.hpp"
#include "scalar_product.hpp"
#include "precise_arithmetic.hpp"
#include "spirv_msl.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using spirv_cross::CompilerMSL;
using spirv_cross::Resource;
using spirv_cross::SPIRType;

constexpr std::string_view revision = "d8e3e2b141b8c8a167b2e3984736a6baacff316c";

std::vector<std::uint32_t> read_words(const char* path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto bytes = input.tellg();
    if (!input || bytes < 20 || bytes > 16 * 1024 * 1024 || bytes % 4)
        throw std::runtime_error("invalid_spirv_size");
    std::vector<std::uint32_t> words(static_cast<std::size_t>(bytes) / 4);
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(words.data()), bytes))
        throw std::runtime_error("cannot_read_spirv");
    return words;
}

std::uint32_t count(const SPIRType& type) {
    if (type.array.empty()) return 1;
    if (type.array.size() != 1 || !type.array_size_literal[0] || !type.array[0])
        throw std::runtime_error("unsupported_descriptor_array_shape");
    return type.array[0];
}

std::uint32_t metal_index(const CompilerMSL& compiler, const Resource& resource) {
    const auto index = compiler.get_automatic_msl_resource_binding(resource.id);
    if (index == std::numeric_limits<std::uint32_t>::max() ||
        compiler.get_automatic_msl_resource_binding_secondary(resource.id) !=
            std::numeric_limits<std::uint32_t>::max())
        throw std::runtime_error("unsupported_metal_resource_binding");
    return index;
}

const char* scalar_type(const SPIRType& type) {
    switch (type.basetype) {
    case SPIRType::Float: return "float";
    case SPIRType::Half: return "float";
    case SPIRType::Int: return "int";
    case SPIRType::UInt: return "uint";
    default: throw std::runtime_error("unsupported_stage_io_type");
    }
}

std::string identifier(std::string name, const char* fallback);

template <class Resources>
void io(std::ostream& out, const CompilerMSL& compiler, const Resources& resources,
        std::uint32_t mesh_vertices = 0) {
    const char* separator = "";
    out << '[';
    for (const auto& resource : resources) {
        if (!compiler.has_decoration(resource.id, spv::DecorationLocation) ||
            compiler.has_decoration(resource.id, spv::DecorationComponent))
            throw std::runtime_error("unsupported_stage_io_location");
        const auto& type = compiler.get_type(resource.type_id);
        if (mesh_vertices && (compiler.has_decoration(resource.id, spv::DecorationPerPrimitiveEXT) ||
                             type.array.size() != 1 || !type.array_size_literal[0] ||
                             type.array[0] != mesh_vertices))
            throw std::runtime_error("unsupported_mesh_varying_shape");
        if ((!mesh_vertices && !type.array.empty()) || type.columns != 1)
            throw std::runtime_error("unsupported_stage_io_shape");
        out << separator << R"({"location":)" << compiler.get_decoration(resource.id, spv::DecorationLocation)
            << R"(,"scalar":")" << scalar_type(type) << R"(","components":)" << type.vecsize
            << R"(,"width":)" << type.width
            << R"(,"name":")" << identifier(resource.name, "unnamed")
            << R"(","flat":)" << compiler.has_decoration(resource.id, spv::DecorationFlat)
            << R"(,"no_perspective":)" << compiler.has_decoration(resource.id, spv::DecorationNoPerspective)
            << R"(,"centroid":)" << compiler.has_decoration(resource.id, spv::DecorationCentroid)
            << R"(,"sample":)" << compiler.has_decoration(resource.id, spv::DecorationSample)
            << R"(,"per_vertex":)" << compiler.has_decoration(resource.id, spv::DecorationPerVertexKHR) << '}';
        separator = ",";
    }
    out << ']';
}

std::string identifier(std::string name, const char* fallback) {
    if (name.empty()) return fallback;
    if (!std::ranges::all_of(name, [](unsigned char c) {
            return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                   (c >= 'a' && c <= 'z') || c == '_';
        })) throw std::runtime_error("unsupported_msl_identifier");
    return name;
}

void translate(const char* source, std::string_view stage, const char* msl_path, const char* abi_path,
               bool inline_precise, bool scalar_regions, bool simd32_vertex, bool indexed_array_image,
               bool indexed_auxiliary) {
    const bool vertex = stage == "vertex";
    const bool mesh = stage == "mesh";
    const bool compute = stage == "compute";
    if (!compute && !vertex && !mesh && stage != "fragment") throw std::runtime_error("unsupported_stage");
    if (mesh && scalar_regions) throw std::runtime_error("unexpected_mesh_transform");
    if (indexed_array_image && stage != "fragment" && !(vertex && simd32_vertex)) throw std::runtime_error("expected_indexed_graphics_stage");
    if (compute && (inline_precise || scalar_regions)) throw std::runtime_error("unexpected_compute_transform");
    const auto model = compute ? spv::ExecutionModelGLCompute :
                       mesh ? spv::ExecutionModelMeshEXT :
                       vertex ? spv::ExecutionModelVertex : spv::ExecutionModelFragment;
    const auto entry = compute ? "compute_main" : mesh ? "mesh_main" : vertex ? "vertex_main" : "fragment_main";
    auto words = read_words(source);
    if (simd32_vertex) {
        if (!vertex) throw std::runtime_error("expected_simd32_vertex_stage");
        if (!bridge::simplify_vertex_vote(words)) {
            for (size_t i=5; i<words.size();) {
                const size_t n=words[i]>>16;
                if (!n || n>words.size()-i) throw std::runtime_error("invalid_spirv_instruction");
                if ((words[i]&65535)==spv::OpGroupNonUniformBallot)
                    throw std::runtime_error("unproven_simd32_vertex_ballot");
                i+=n;
            }
        }
    }
    if (indexed_auxiliary && !(simd32_vertex || stage == "fragment"))
        throw std::runtime_error("unexpected_indexed_auxiliary_stage");
    // Audit the same validated instruction stream passed to SPIRV-Cross.
    const auto audit = indexed_auxiliary ? words : std::vector<uint32_t>{};
    CompilerMSL compiler(std::move(words));
    const auto entries = compiler.get_entry_points_and_stages();
    if (entries.size() != 1 || entries[0].execution_model != model || entries[0].name != "main")
        throw std::runtime_error("unexpected_spirv_entry_point");

    const auto resources = compiler.get_shader_resources(compiler.get_active_interface_variables());
    if (!resources.sampled_images.empty() || (!compute && !resources.storage_images.empty()) ||
        !resources.subpass_inputs.empty() || !resources.atomic_counters.empty() ||
        !resources.acceleration_structures.empty() || !resources.tensors.empty() ||
        !resources.gl_plain_uniforms.empty() || !resources.shader_record_buffers.empty() ||
        resources.push_constant_buffers.size() > 1)
        throw std::runtime_error("unsupported_spirv_resource_class");

    // The native route must originate in the compiler's fragment builtin,
    // never a user varying named after it. SPIRV-Cross maps this decoration
    // to a center-perspective float3 supplied directly by the rasterizer.
    bool native_barycentric = false;
    for (const auto& input : resources.builtin_inputs) {
        if (input.builtin == spv::BuiltInBaryCoordNoPerspKHR)
            throw std::runtime_error("unsupported_native_barycentric");
        if (input.builtin != spv::BuiltInBaryCoordKHR) continue;
        const auto& type = compiler.get_type(input.value_type_id);
        const auto id = input.resource.id;
        if (stage != "fragment" || native_barycentric ||
            type.basetype != SPIRType::Float || type.width != 32 || type.vecsize != 3 ||
            type.columns != 1 || !type.array.empty() ||
            !compiler.has_decoration(id, spv::DecorationBuiltIn) ||
            compiler.get_decoration(id, spv::DecorationBuiltIn) != spv::BuiltInBaryCoordKHR ||
            std::ranges::find(compiler.get_declared_capabilities(), spv::CapabilityFragmentBarycentricKHR)
                == compiler.get_declared_capabilities().end() ||
            std::ranges::find(compiler.get_declared_extensions(), "SPV_KHR_fragment_shader_barycentric")
                == compiler.get_declared_extensions().end())
            throw std::runtime_error("unsupported_native_barycentric");
        for (auto decoration : {spv::DecorationCentroid, spv::DecorationSample, spv::DecorationFlat,
                                spv::DecorationNoPerspective, spv::DecorationPerVertexKHR, spv::DecorationLocation})
            if (compiler.has_decoration(id, decoration))
                throw std::runtime_error("unsupported_native_barycentric");
        native_barycentric = true;
    }
    bridge::MeshStage mesh_info;
    std::ostringstream mesh_outputs;
    if (mesh) {
        if (!resources.stage_inputs.empty()) throw std::runtime_error("unsupported_mesh_stage_inputs");
        mesh_info = bridge::reflect_mesh(compiler);
        mesh_outputs << std::boolalpha;
        io(mesh_outputs, compiler, resources.stage_outputs, mesh_info.vertices);
    }
    CompilerMSL::Options options;
    if (mesh) options.set_msl_version(3, 0);
    else options.set_msl_version(2, 3);
    // Storage arrays occupy consecutive slots after the push block.
    // Keep the usual ABI unless a fragment array reaches slot 25.
    bool wide_fragment = false;
    if (stage == "fragment")
        for (const auto& b : resources.storage_buffers)
            if (count(compiler.get_type(b.type_id)) >= 25) wide_fragment = true;
    if (compute || mesh || wide_fragment) options.buffer_size_buffer_index = 30;
    compiler.set_msl_options(options);
    compiler.rename_entry_point("main", entry, model);
    compiler.set_entry_point(entry, model);
    auto msl = compute ? bridge::compile_compute_views(compiler) :
        inline_precise ? bridge::inline_precise_arithmetic(compiler.compile()) : compiler.compile();
    if (!vertex && scalar_regions)
        msl = bridge::simplify_loop_products(std::move(msl));
    if (compiler.needs_swizzle_buffer() || compiler.needs_view_mask_buffer())
        throw std::runtime_error("unsupported_metal_auxiliary_binding");

    if (native_barycentric && msl.find("[[barycentric_coord, center_perspective]]") == std::string::npos)
        throw std::runtime_error("missing_native_barycentric");
    std::ofstream abi(abi_path);
    abi << std::boolalpha << R"({"entry_point":")" << entry << R"(","resources":[)";
    const char* separator = "";
    bool found_array = false, found_auxiliary = false;
    const auto describe = [&](const auto& bindings, std::string_view type, bool storage) {
        for (const auto& b : bindings) {
            if (!compiler.has_decoration(b.id, spv::DecorationDescriptorSet) ||
                !compiler.has_decoration(b.id, spv::DecorationBinding))
                throw std::runtime_error("missing_spirv_descriptor_location");
            const auto& shader_type = compiler.get_type(b.type_id);
            const auto needs_size = storage && compiler.buffer_requires_array_length(b.id);
            abi << separator << R"({"type":")" << type << R"(","set":)"
                << compiler.get_decoration(b.id, spv::DecorationDescriptorSet)
                << R"(,"binding":)" << compiler.get_decoration(b.id, spv::DecorationBinding)
                << R"(,"metal_index":)" << metal_index(compiler, b)
                << R"(,"count":)" << count(shader_type)
                << R"(,"needs_byte_size":)" << needs_size;
            const auto slot = compiler.get_decoration(b.id, spv::DecorationBinding);
            if (indexed_auxiliary && storage && (vertex ? slot == 61 : slot == 126 || slot == 127)) {
                const auto& block = compiler.get_type(b.base_type_id);
                if (found_auxiliary || needs_size || !shader_type.array.empty() ||
                    compiler.get_decoration(b.id, spv::DecorationDescriptorSet) != 0 ||
                    block.member_types.size() != 1 || compiler.type_struct_member_offset(block, 0) ||
                    compiler.type_struct_member_array_stride(block, 0) != 4)
                    throw std::runtime_error("invalid_indexed_auxiliary_buffer");
                const auto& member = compiler.get_type(block.member_types[0]);
                if (member.basetype != SPIRType::UInt || member.width != 32 || member.vecsize != 1 ||
                    member.columns != 1 || member.array.size() != 1 || member.array[0] != 0)
                    throw std::runtime_error("invalid_indexed_auxiliary_type");
                abi << R"(,"minimum_dwords":)" << bridge::data_bytes(audit,b.id)/4;
                found_auxiliary = true;
            }
            if (type == "storage_image") {
                const auto& image = shader_type.image;
                if (image.ms || image.depth || image.sampled != 2 ||
                    !(image.dim == spv::Dim2D || (image.dim == spv::Dim3D && !image.arrayed)))
                    throw std::runtime_error("unsupported_storage_image_shape");
                const auto& component = compiler.get_type(image.type);
                const auto shape = image.dim == spv::Dim3D ? "3d" : image.arrayed ? "2d_array" : "2d";
                abi << R"(,"shape":")" << shape << R"(","sample_scalar":")" << scalar_type(component)
                    << R"(","format":)" << static_cast<unsigned>(image.format);
            }
            if (type == "sampled_image") {
                const auto& image = shader_type.image;
                const auto& component = compiler.get_type(image.type);
                const auto binding = compiler.get_decoration(b.id, spv::DecorationBinding);
                const bool float_view = !image.depth && image.sampled == 1 &&
                    compiler.get_decoration(b.id, spv::DecorationDescriptorSet) == 0 &&
                    component.basetype == SPIRType::Float && component.width == 32 &&
                    component.vecsize == 1 && component.columns == 1;
                const bool volume = image.dim == spv::Dim3D && !image.arrayed && float_view &&
                    ((compute && binding == 7) || (stage == "fragment" && binding == 72));
                if ((image.dim != spv::Dim2D && !volume) || image.ms)
                    throw std::runtime_error("unsupported_metal_image_shape");
                if (image.arrayed && compute) {
                    if (!float_view || binding != 4)
                        throw std::runtime_error("unsupported_compute_sampled_array");
                } else if (image.arrayed) {
                    // Main 4 and Fragment 69 can be an array of 2D-array descriptors.
                    // Descriptor count and the individual layer counts are independent.
                    const auto first = metal_index(compiler,b);
                    if (!indexed_array_image || found_array || !float_view || binding != (vertex ? 4u : 69u) ||
                        count(shader_type) > 64 || first >= 128 || count(shader_type) > 128-first)
                        throw std::runtime_error("unsupported_metal_image_shape");
                    found_array = true;
                } else if (stage == "fragment" && binding == 75) {
                    // AnyPS5 sampled unsigned 2D image (65 + 8 + 2).
                    const auto first = metal_index(compiler,b);
                    if (image.depth || image.sampled != 1 ||
                        compiler.get_decoration(b.id, spv::DecorationDescriptorSet) != 0 ||
                        component.basetype != SPIRType::UInt || component.width != 32 ||
                        component.vecsize != 1 || component.columns != 1 ||
                        count(shader_type) > 64 || first >= 128 || count(shader_type) > 128-first)
                        throw std::runtime_error("unsupported_metal_image_shape");
                }
                abi << R"(,"shape":")" << (volume ? "3d" : image.arrayed ? "2d_array" : "2d")
                    << R"(","sample_scalar":")" << scalar_type(component) << '"';
            }
            abi << '}';
            separator = ",";
        }
    };
    describe(resources.storage_buffers, "storage_buffer", true);
    if (indexed_auxiliary && !found_auxiliary)
        throw std::runtime_error("missing_indexed_auxiliary_buffer");
    describe(resources.uniform_buffers, "uniform_buffer", false);
    if (compute) describe(resources.storage_images, "storage_image", false);
    describe(resources.separate_images, "sampled_image", false);
    if (indexed_array_image && !found_array)
        throw std::runtime_error("missing_indexed_array_image");
    describe(resources.separate_samplers, "sampler", false);
    abi << R"(],"buffer_size_table_index":)";
    if (compiler.needs_buffer_size_buffer()) abi << options.buffer_size_buffer_index;
    else abi << "null";
    abi << R"(,"push_constant":)";
    if (resources.push_constant_buffers.empty()) {
        abi << "null";
    } else {
        const auto& b = resources.push_constant_buffers.front();
        const auto& block = compiler.get_type(b.base_type_id);
        if (block.member_types.size() != 1) throw std::runtime_error("unsupported_push_layout");
        const auto& member = compiler.get_type(block.member_types[0]);
        if (member.basetype != SPIRType::UInt || member.width != 32 || member.vecsize != 1 ||
            member.columns != 1 || member.array.size() != 1 ||
            compiler.type_struct_member_offset(block, 0) || compiler.type_struct_member_array_stride(block, 0) != 4)
            throw std::runtime_error("unsupported_push_layout");
        abi << R"({"metal_index":)" << metal_index(compiler, b)
            << R"(,"declared_bytes":)" << compiler.get_declared_struct_size(block)
            << R"(,"dwords":)" << count(member)
            << R"(,"active_member_ranges":)" << compiler.get_active_buffer_ranges(b.id).size()
            << R"(,"variable":")" << identifier(compiler.get_name(b.id), "vsharp")
            << R"(","struct_type":")" << identifier(compiler.get_name(b.base_type_id), "BufferResource")
            << R"(","member":")" << identifier(compiler.get_member_name(b.base_type_id, 0), "_m0") << R"("})";
    }
    if (compute) {
        if (!compiler.get_execution_mode_bitset().get(spv::ExecutionModeLocalSize) ||
            compiler.get_execution_mode_bitset().get(spv::ExecutionModeLocalSizeId))
            throw std::runtime_error("unsupported_compute_local_size");
        abi << R"(,"local":[)";
        for (unsigned i = 0; i < 3; ++i) {
            auto n = compiler.get_execution_mode_argument(spv::ExecutionModeLocalSize,i);
            if (!n) throw std::runtime_error("invalid_compute_local_size");
            abi << (i ? "," : "") << n;
        }
        abi << ']';
    }
    if (mesh) {
        const auto& [x, y, z] = mesh_info.local;
        abi << R"(,"local":[)" << x << ',' << y << ',' << z << ']'
            << R"(,"output_vertices":)" << mesh_info.vertices
            << R"(,"output_primitives":)" << mesh_info.primitives
            << R"(,"output_topology":")" << mesh_info.topology << '"'
            << R"(,"writes_layer":)" << mesh_info.writes_layer;
    }
    if (native_barycentric) abi << R"(,"native_barycentric":true)";
    abi << R"(,"inputs":)";
    io(abi, compiler, resources.stage_inputs);
    abi << R"(,"outputs":)";
    if (mesh) abi << mesh_outputs.str();
    else io(abi, compiler, resources.stage_outputs);
    abi << "}\n";
    abi.close();
    if (!abi) throw std::runtime_error("cannot_write_stage_abi");
    std::ofstream output(msl_path);
    output << msl;
    output.close();
    if (!output) throw std::runtime_error("cannot_write_msl");
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--revision") {
        std::cout << revision << '\n';
        return 0;
    }
    // Only use for validated paired compiler modules targeting 32 lanes.
    const bool indexed_auxiliary = argc >= 6 && std::string_view(argv[argc-1]) == "--indexed-auxiliary";
    if (indexed_auxiliary) --argc;
    const bool indexed_array_image = argc >= 6 && std::string_view(argv[argc-1]) == "--indexed-array-image";
    if (indexed_array_image) --argc;
    const bool simd32_vertex = argc >= 6 && std::string_view(argv[argc-1]) == "--simd32-vertex";
    if (simd32_vertex) --argc;
    const bool inline_precise = argc >= 6 && std::string_view(argv[5]) == "--inline-precise";
    const bool regions = inline_precise && argc == 7 && std::string_view(argv[6]) == "--scalar-regions";
    if (argc != 5 && !(argc == 6 && inline_precise) && !regions)
        throw std::runtime_error("expected INPUT.spv vertex|mesh|fragment|compute OUTPUT.metal OUTPUT.json [--inline-precise [--scalar-regions]] [--simd32-vertex] [--indexed-array-image] [--indexed-auxiliary]");
    translate(argv[1], argv[2], argv[3], argv[4], inline_precise, regions, simd32_vertex, indexed_array_image, indexed_auxiliary);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
