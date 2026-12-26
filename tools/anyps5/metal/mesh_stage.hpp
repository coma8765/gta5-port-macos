#pragma once

#include "spirv_msl.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace bridge {

struct MeshStage {
    std::array<std::uint32_t, 3> local{};
    std::uint32_t vertices{}, primitives{};
    const char* topology{};
    bool writes_layer{};
};

// Read the original entry before SPIRV-Cross builds its wrapper and strips
// the outer vertex/primitive extents for the Metal mesh output structures.
inline MeshStage reflect_mesh(spirv_cross::CompilerMSL& compiler) {
    const auto& caps = compiler.get_declared_capabilities();
    const auto& extensions = compiler.get_declared_extensions();
    if (compiler.get_execution_model() != spv::ExecutionModelMeshEXT ||
        std::find(caps.begin(), caps.end(), spv::CapabilityMeshShadingEXT) == caps.end() ||
        std::find(extensions.begin(), extensions.end(), "SPV_EXT_mesh_shader") == extensions.end())
        throw std::runtime_error("expected_ext_mesh_shader");

    const auto entries = compiler.get_entry_points_and_stages();
    if (entries.size() != 1) throw std::runtime_error("expected_single_mesh_entry");
    const auto& entry = compiler.get_entry_point(entries.front().name, spv::ExecutionModelMeshEXT);
    for (auto id : entry.interface_variables)
        if (compiler.get_storage_class(id) == spv::StorageClassTaskPayloadWorkgroupEXT)
            throw std::runtime_error("unsupported_mesh_task_payload");

    const auto& modes = compiler.get_execution_mode_bitset();
    spirv_cross::SpecializationConstant x{}, y{}, z{};
    compiler.get_work_group_size_specialization_constants(x, y, z);
    if (!modes.get(spv::ExecutionModeLocalSize) || modes.get(spv::ExecutionModeLocalSizeId) ||
        x.id || y.id || z.id)
        throw std::runtime_error("unsupported_mesh_local_size");
    MeshStage mesh;
    std::uint32_t threads = 1;
    for (unsigned i = 0; i < mesh.local.size(); ++i) {
        const auto n = compiler.get_execution_mode_argument(spv::ExecutionModeLocalSize, i);
        if (!n || n > std::numeric_limits<std::uint32_t>::max() / threads)
            throw std::runtime_error("invalid_mesh_local_size");
        threads *= n;
        mesh.local[i] = n;
    }

    const bool points = modes.get(spv::ExecutionModeOutputPoints);
    const bool lines = modes.get(spv::ExecutionModeOutputLinesEXT);
    const bool triangles = modes.get(spv::ExecutionModeOutputTrianglesEXT);
    if (points + lines + triangles != 1)
        throw std::runtime_error("unsupported_mesh_output_topology");
    mesh.topology = triangles ? "triangle" : lines ? "line" : "point";
    mesh.vertices = compiler.get_execution_mode_argument(spv::ExecutionModeOutputVertices);
    mesh.primitives = compiler.get_execution_mode_argument(spv::ExecutionModeOutputPrimitivesEXT);
    if (!mesh.vertices || !mesh.primitives)
        throw std::runtime_error("invalid_mesh_output_extent");

    compiler.update_active_builtins();
    const auto output = [&](spv::BuiltIn builtin) {
        return compiler.has_active_builtin(builtin, spv::StorageClassOutput);
    };
    const auto indices = triangles ? spv::BuiltInPrimitiveTriangleIndicesEXT :
                         lines ? spv::BuiltInPrimitiveLineIndicesEXT : spv::BuiltInPrimitivePointIndicesEXT;
    if (!output(spv::BuiltInPosition) || !output(indices))
        throw std::runtime_error("missing_mesh_raster_outputs");
    // Cross suppresses this attribute for MSL 3.0. Never silently discard it.
    if (output(spv::BuiltInPrimitiveShadingRateKHR))
        throw std::runtime_error("unsupported_mesh_shading_rate");
    mesh.writes_layer = output(spv::BuiltInLayer);
    return mesh;
}

}
