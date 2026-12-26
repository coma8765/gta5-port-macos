#pragma once
#import <Metal/Metal.h>
#include "../../../experiments/gpu/native_metal_stage.hpp"
#include "compute_views.hpp"
#include "mesh_stage.hpp"
#include "precise_arithmetic.hpp"
#include "scalar_product.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace bridge {
inline std::vector<uint32_t> load_module(const char* file) {
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    const std::streamoff size = input.tellg();
    if (!input || size < 20 || size > 16*1024*1024 || size % 4)
        throw std::runtime_error("invalid SPIR-V size");
    std::vector<uint32_t> words(size/4);
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(words.data()), size) ||
        words.front() != 0x07230203 || !words[3] || words[3] > (1u << 22))
        throw std::runtime_error("invalid SPIR-V header");
    return words;
}

inline std::string translate(spirv_cross::CompilerMSL& compiler, bool capture_vertices = false,
                             bool optimize_products = true, bool allow_compute = false) {
    const auto entries = compiler.get_entry_points_and_stages();
    if (entries.size() != 1) throw std::runtime_error("expected one entry point");
    const auto model = entries.front().execution_model;
    const bool mesh = model == spv::ExecutionModelMeshEXT;
    if (mesh) {
        if (capture_vertices) throw std::runtime_error("mesh_vertex_capture_unsupported");
        reflect_mesh(compiler);
    }
    if (!mesh && model != spv::ExecutionModelVertex && model != spv::ExecutionModelFragment &&
        !(allow_compute && model == spv::ExecutionModelGLCompute))
        throw std::runtime_error("unsupported graphics stage");
    compiler.rename_entry_point(entries.front().name, "archive_main", model);
    compiler.set_entry_point("archive_main", model);
    spirv_cross::CompilerMSL::Options options;
    if (model == spv::ExecutionModelGLCompute) options.set_msl_version(2,3);
    else if (mesh) options.set_msl_version(3,0);
    else options.set_msl_version(3,1);
    // Expanded storage arrays can occupy the default size-table slot (25).
    // The last Metal buffer slot leaves 0..29 for ordinary resources.
    options.buffer_size_buffer_index = 30;
    // Metal vertex functions cannot read the SIMD lane ID. Use Cross's
    // vertex-to-buffer kernel ABI for such modules, retaining subgroup ops.
    compiler.update_active_builtins();
    const bool kernel = model == spv::ExecutionModelVertex &&
        (capture_vertices || compiler.has_active_builtin(spv::BuiltInSubgroupLocalInvocationId, spv::StorageClassInput));
    options.vertex_for_tessellation = kernel;
    compiler.set_msl_options(options);
    if (model == spv::ExecutionModelGLCompute) return compile_compute_views(compiler);
    auto source = inline_precise_arithmetic(compiler.compile());
    if (optimize_products && model == spv::ExecutionModelFragment)
        source = simplify_loop_products(std::move(source));
    return source;
}

inline id<MTLFunction> compile_source(id<MTLDevice> device, spirv_cross::CompilerMSL& compiler,
                                      const std::string& source) {
    const auto model = compiler.get_execution_model();
    const bool kernel = model == spv::ExecutionModelGLCompute ||
                        compiler.get_msl_options().vertex_for_tessellation;
    auto opts = [MTLCompileOptions new];
    opts.languageVersion = model == spv::ExecutionModelMeshEXT ? MTLLanguageVersion3_0 : MTLLanguageVersion3_1;
    if (@available(macOS 15.0, *)) opts.mathMode = MTLMathModeSafe;
    else throw std::runtime_error("requires macOS 15 or later");
    NSError* error = nil;
    auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                       options:opts error:&error];
    if (!library) {
        // Warnings can precede the actionable diagnostic by many kilobytes.
        std::string text = error.localizedDescription.UTF8String ?: "Metal compilation failed";
        const auto pos = text.find("error:");
        if (pos != std::string::npos) text.erase(0,pos);
        throw std::runtime_error(text.substr(0,text.find('\n')));
    }
    const auto type = kernel ? MTLFunctionTypeKernel :
        model == spv::ExecutionModelMeshEXT ? MTLFunctionTypeMesh :
        model == spv::ExecutionModelVertex ? MTLFunctionTypeVertex : MTLFunctionTypeFragment;
    // compile_modules checks the module defaults only. Metal requires a
    // specialized function even for optional constants with SPIR-V defaults.
    // Live dispatch must apply the specific request's specialization.
    if (model == spv::ExecutionModelGLCompute) {
        auto values = [MTLFunctionConstantValues new];
        auto function = [library newFunctionWithName:@"archive_main" constantValues:values error:&error];
        if (!function || function.device != device || function.functionType != type)
            throw std::runtime_error("compute function specialization failed");
        return function;
    }
    auto fn = ps5::gpu::native_metal::resolve(device, library, @"archive_main", type);
    if (!fn) throw std::runtime_error("missing Metal stage entry");
    return fn;
}

inline id<MTLFunction> lower(id<MTLDevice> device, spirv_cross::CompilerMSL& compiler) {
    return compile_source(device,compiler,translate(compiler));
}
}
