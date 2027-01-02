#include "scalar_product.hpp"
#include "vertex_ballot.hpp"
#include "precise_arithmetic.hpp"
#include "spirv_msl.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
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
void io(std::ostream& out, const CompilerMSL& compiler, const Resources& resources) {
    const char* separator = "";
    out << '[';
    for (const auto& resource : resources) {
        if (!compiler.has_decoration(resource.id, spv::DecorationLocation) ||
            compiler.has_decoration(resource.id, spv::DecorationComponent))
            throw std::runtime_error("unsupported_stage_io_location");
        const auto& type = compiler.get_type(resource.type_id);
        if (!type.array.empty() || type.columns != 1)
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

void translate(const char* source, std::string_view stage, const char* msl_path, const char* abi_path, bool inline_precise, bool scalar_regions) {
    const bool indexed = stage == "indexed-vertex" || stage == "lowered-indexed-vertex";
    const bool vertex = indexed || stage == "vertex";
    if (!vertex && stage != "fragment") throw std::runtime_error("unsupported_stage");
    const auto model = vertex ? spv::ExecutionModelVertex : spv::ExecutionModelFragment;
    const auto entry = vertex ? "vertex_main" : "fragment_main";
    auto words = read_words(source);
    if (stage == "indexed-vertex") bridge::lower_vertex_ballots(words);
    CompilerMSL compiler(std::move(words));
    const auto entries = compiler.get_entry_points_and_stages();
    if (entries.size() != 1 || entries[0].execution_model != model || entries[0].name != "main")
        throw std::runtime_error("unexpected_spirv_entry_point");

    if (indexed) {
        compiler.update_active_builtins();
        if (compiler.has_active_builtin(spv::BuiltInSubgroupLocalInvocationId, spv::StorageClassInput))
            throw std::runtime_error("unsupported_vertex_lane");
    }
    const auto resources = compiler.get_shader_resources(compiler.get_active_interface_variables());
    if (!resources.sampled_images.empty() || !resources.storage_images.empty() ||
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
    CompilerMSL::Options options;
    options.set_msl_version(2, 3);
    compiler.set_msl_options(options);
    compiler.rename_entry_point("main", entry, model);
    compiler.set_entry_point(entry, model);
    auto msl = inline_precise ? bridge::inline_precise_arithmetic(compiler.compile()) : compiler.compile();
    if (!vertex && scalar_regions)
        msl = bridge::simplify_loop_products(std::move(msl));
    if (compiler.needs_swizzle_buffer() || compiler.needs_view_mask_buffer())
        throw std::runtime_error("unsupported_metal_auxiliary_binding");

    if (native_barycentric && msl.find("[[barycentric_coord, center_perspective]]") == std::string::npos)
        throw std::runtime_error("missing_native_barycentric");
    std::ofstream abi(abi_path);
    abi << std::boolalpha << R"({"entry_point":")" << entry << R"(","resources":[)";
    const char* separator = "";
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
            if (type == "sampled_image") {
                if (shader_type.image.dim != spv::Dim2D || shader_type.image.ms ||
                    (shader_type.image.arrayed && (vertex || shader_type.image.depth)))
                    throw std::runtime_error("unsupported_metal_image_shape");
                const auto& component = compiler.get_type(shader_type.image.type);
                if (shader_type.image.arrayed && component.basetype != SPIRType::Float)
                    throw std::runtime_error("unsupported_metal_image_shape");
                abi << R"(,"shape":")" << (shader_type.image.arrayed ? "2d_array" : "2d")
                    << R"(","sample_scalar":")" << scalar_type(component) << '"';
            }
            abi << '}';
            separator = ",";
        }
    };
    describe(resources.storage_buffers, "storage_buffer", true);
    describe(resources.uniform_buffers, "uniform_buffer", false);
    describe(resources.separate_images, "sampled_image", false);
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
    if (native_barycentric) abi << R"(,"native_barycentric":true)";
    abi << R"(,"inputs":)";
    io(abi, compiler, resources.stage_inputs);
    abi << R"(,"outputs":)";
    io(abi, compiler, resources.stage_outputs);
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
    // Let the packer validate and fingerprint the exact input to Cross.
    // Keep the one-shot indexed-vertex mode for standalone diagnostics.
    if (argc == 4 && std::string_view(argv[1]) == "--lower-indexed") {
        auto words = read_words(argv[2]);
        bridge::lower_vertex_ballots(words);
        std::ofstream output(argv[3], std::ios::binary);
        output.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(words[0]));
        output.close();
        if (!output) throw std::runtime_error("cannot_write_lowered_spirv");
        return 0;
    }
    const bool inline_precise = argc >= 6 && std::string_view(argv[5]) == "--inline-precise";
    const bool regions = inline_precise && argc == 7 && std::string_view(argv[6]) == "--scalar-regions";
    if (argc != 5 && !(argc == 6 && inline_precise) && !regions)
        throw std::runtime_error("expected INPUT.spv vertex|indexed-vertex|fragment OUTPUT.metal OUTPUT.json [--inline-precise [--scalar-regions]]");
    translate(argv[1], argv[2], argv[3], argv[4], inline_precise, regions);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
