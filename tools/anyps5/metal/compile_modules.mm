#import <Metal/Metal.h>
#include "spirv_msl.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
std::vector<uint32_t> load(const char* file) {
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

bool compile(id<MTLDevice> device, const char* file) {
    spirv_cross::CompilerMSL compiler(load(file));
    const auto entries = compiler.get_entry_points_and_stages();
    if (entries.size() != 1) throw std::runtime_error("expected one entry point");
    const auto model = entries.front().execution_model;
    if (model != spv::ExecutionModelVertex && model != spv::ExecutionModelFragment)
        throw std::runtime_error("unsupported graphics stage");
    compiler.rename_entry_point(entries.front().name, "archive_main", model);
    compiler.set_entry_point("archive_main", model);
    spirv_cross::CompilerMSL::Options options;
    options.set_msl_version(3,1);
    // Expanded storage arrays can occupy the default size-table slot (25).
    // The last Metal buffer slot leaves 0..29 for ordinary resources.
    options.buffer_size_buffer_index = 30;
    // Metal vertex functions cannot read the SIMD lane ID. Use Cross's
    // vertex-to-buffer kernel ABI for such modules, retaining subgroup ops.
    compiler.update_active_builtins();
    const bool kernel = model == spv::ExecutionModelVertex &&
        compiler.has_active_builtin(spv::BuiltInSubgroupLocalInvocationId, spv::StorageClassInput);
    options.vertex_for_tessellation = kernel;
    compiler.set_msl_options(options);
    const auto source = compiler.compile();
    auto opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion3_1;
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
    auto fn = [library newFunctionWithName:@"archive_main"];
    if (!fn || fn.functionType != (kernel ? MTLFunctionTypeKernel : model == spv::ExecutionModelVertex ?
                                     MTLFunctionTypeVertex : MTLFunctionTypeFragment))
        throw std::runtime_error("missing Metal stage entry");
    if (kernel && ![device newComputePipelineStateWithFunction:fn error:&error])
        throw std::runtime_error(error.localizedDescription.UTF8String);
    return kernel;
}
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: compile_modules stage.spv [...]\n";
        return 2;
    }
    auto device = MTLCreateSystemDefaultDevice();
    if (!device) return 77;
    bool failed = false;
    for (int i = 1; i < argc; ++i) @autoreleasepool {
        try {
            const bool kernel = compile(device,argv[i]);
            std::cout << argv[i] << (kernel ? " ok vertex-kernel\n" : " ok\n");
        } catch (const std::exception& e) {
            std::string reason(e.what());
            std::replace(reason.begin(), reason.end(), '\n', ' ');
            std::cout << argv[i] << " error " << reason.substr(0,512) << '\n';
            failed = true;
        }
    }
    return failed ? 1 : 0;
}
