#include "metal_stage.hpp"

#include <array>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace spirv_cross;
constexpr unsigned output_slot = 28;
using Position = std::array<float,4>;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// Inputs must already have passed spirv-val. The archive registration
// diagnostic emits wave64. The generated lane fixture explicitly tests 32.
bool logical_memory(const std::vector<uint32_t>& words) {
    for (size_t i = 5; i < words.size();) {
        const size_t count = words[i] >> 16;
        require(count && count <= words.size()-i, "invalid_spirv_instruction");
        if ((words[i]&65535u) == spv::OpMemoryModel)
            return count == 3 && words[i+1] == spv::AddressingModelLogical;
        i += count;
    }
    return false;
}

bool output_only(MTLComputePipelineReflection* reflection) {
    if (reflection.bindings.count != 1) return false;
    auto arg = reflection.bindings.firstObject;
    if (arg.type != MTLBindingTypeBuffer || arg.index != output_slot ||
        arg.access == MTLBindingAccessReadOnly) return false;
    id<MTLBufferBinding> output = (id<MTLBufferBinding>)arg;
    auto fields = output.bufferStructType.members;
    return output.bufferDataSize == sizeof(Position) && fields.count == 1 &&
           fields.firstObject.offset == 0 && fields.firstObject.dataType == MTLDataTypeFloat4;
}

void probe(id<MTLDevice> device, const char* file, bool fixture) {
    const auto words = bridge::load_module(file);
    CompilerMSL compiler(words);
    const auto entries = compiler.get_entry_points_and_stages();
    require(entries.size() == 1 && entries.front().execution_model == spv::ExecutionModelVertex,
            "expected_vertex_stage");
    compiler.update_active_builtins();
    require(compiler.has_active_builtin(spv::BuiltInSubgroupLocalInvocationId, spv::StorageClassInput),
            "missing_subgroup_lane");
    const auto resources = compiler.get_shader_resources(compiler.get_active_interface_variables());
    const auto inputs = resources.stage_inputs.size() + resources.uniform_buffers.size() +
        resources.storage_buffers.size() + resources.push_constant_buffers.size() +
        resources.sampled_images.size() + resources.storage_images.size() +
        resources.separate_images.size() + resources.separate_samplers.size() +
        resources.subpass_inputs.size() + resources.atomic_counters.size() +
        resources.acceleration_structures.size() + resources.tensors.size() +
        resources.shader_record_buffers.size() + resources.gl_plain_uniforms.size();
    auto fn = bridge::lower(device,compiler);
    require(fn.functionType == MTLFunctionTypeKernel, "missing_wave_kernel");
    NSError* error = nil;
    MTLComputePipelineReflection* reflection = nil;
    auto pipeline = [device newComputePipelineStateWithFunction:fn
        options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo
        reflection:&reflection error:&error];
    require(pipeline && reflection, "wave_pipeline");
    const unsigned wave = fixture ? 32 : 64;
    const auto width = pipeline.threadExecutionWidth;
    std::string blockers;
    if (width != wave || pipeline.maxTotalThreadsPerThreadgroup < wave)
        blockers += " wave_mismatch";
    if (resources.builtin_inputs.size() != 1) blockers += " additional_builtin_inputs";
    if (inputs) blockers += " unresolved_inputs=" + std::to_string(inputs);
    if (!logical_memory(words)) blockers += " nonlogical_memory";
    if (!resources.stage_outputs.empty() || resources.builtin_outputs.size() != 1 ||
        resources.builtin_outputs.front().builtin != spv::BuiltInPosition || !output_only(reflection))
        blockers += " unsupported_bindings";
    if (!blockers.empty())
        throw std::runtime_error("guest=" + std::to_string(wave) + " host=" +
                                 std::to_string(width) + blockers);

    // A single complete wave at grid origin zero. No indices, vertex fetch,
    // external storage or raster side effects are authorized by this probe.
    auto dst = [device newBufferWithLength:wave*sizeof(Position) options:MTLResourceStorageModeShared];
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    auto encoder = [commands computeCommandEncoder];
    require(dst && encoder, "wave_allocation");
    std::memset(dst.contents,0xff,dst.length);
    [encoder setComputePipelineState:pipeline];
    // SPIRV-Cross checks [[grid_size]] before the vertex output store.
    // The stage-in region and dispatch must cover the same complete wave.
    [encoder setStageInRegion:MTLRegionMake1D(0,wave)];
    [encoder setBuffer:dst offset:0 atIndex:output_slot];
    [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(wave,1,1)];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusCompleted, "wave_execution");
    Position sentinel;
    std::memset(sentinel.data(),0xff,sizeof(sentinel));
    for (unsigned i = 0; i < wave; ++i) {
        Position p;
        std::memcpy(p.data(), static_cast<const uint8_t*>(dst.contents)+i*sizeof(Position),sizeof(p));
        require(std::memcmp(p.data(),sentinel.data(),sizeof(p)) != 0, "unverified_lane_store");
        if (fixture) require(p == Position{float(i),0,0,1}, "lane_output_mismatch");
    }
    std::cout << file << (fixture ? " verified_lanes=" : " dispatched_lanes=") << wave << '\n';
}
}

int main(int argc, char** argv) {
    const bool fixture = argc > 1 && std::string_view(argv[1]) == "--self-test";
    if (argc < 2 || (fixture && argc != 3)) {
        std::cerr << "usage: wave_probe [--self-test] module.spv [...]\n";
        return 2;
    }
    auto device = MTLCreateSystemDefaultDevice();
    if (!device) return 77;
    bool failed = false;
    for (int i = fixture ? 2 : 1; i < argc; ++i) @autoreleasepool {
        try { probe(device, argv[i], fixture); }
        catch (const std::exception& e) {
            failed = true;
            std::cout << argv[i] << " rejected " << e.what() << '\n';
        }
    }
    return failed ? 1 : 0;
}
