#include "metal_stage.hpp"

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
            spirv_cross::CompilerMSL compiler(bridge::load_module(argv[i]));
            auto source = bridge::translate(compiler,false,true,true);
            auto fn = bridge::compile_source(device,compiler,source);
            const bool kernel = fn.functionType == MTLFunctionTypeKernel;
            NSError* error = nil;
            if (kernel && ![device newComputePipelineStateWithFunction:fn error:&error])
                throw std::runtime_error(error.localizedDescription.UTF8String);
            std::cout << argv[i] << (compiler.get_execution_model() == spv::ExecutionModelGLCompute ?
                " ok compute-kernel\n" : kernel ? " ok vertex-kernel\n" : " ok\n");
        } catch (const std::exception& e) {
            std::string reason(e.what());
            std::replace(reason.begin(), reason.end(), '\n', ' ');
            std::cout << argv[i] << " error " << reason.substr(0,512) << '\n';
            failed = true;
        }
    }
    return failed ? 1 : 0;
}
