#include "metal_stage.hpp"
#include "wave64.hpp"
#include "cli_resources.hpp"
#include <cstring>

namespace {
using namespace bridge;
void run(id<MTLDevice> device, const char* path, const char* directory, bool test, bool timing) {
    auto words = load_module(path);
    spirv_cross::CompilerMSL compiler(words);
    auto source = wave64_source(translate(compiler,true),words);
    auto plan = reflect(compiler,words);
    require_binding(plan.kernel && compiler.get_shader_resources().stage_inputs.empty(),
                    "vertex kernel without stage inputs required");
    auto fn = compile_source(device,compiler,source);
    NSError* error = nil;
    MTLComputePipelineReflection* reflection = nil;
    auto pipeline = [device newComputePipelineStateWithFunction:fn
        options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo
        reflection:&reflection error:&error];
    require_binding(pipeline && pipeline.threadExecutionWidth == 32 &&
                    pipeline.maxTotalThreadsPerThreadgroup >= 64, "requires two SIMD32 groups");
    NSUInteger stride = 0;
    for (id<MTLBinding> item in reflection.bindings) {
        if (item.type != MTLBindingTypeBuffer || item.index != 28) continue;
        id<MTLBufferBinding> output = (id<MTLBufferBinding>)item;
        require_binding(output.access != MTLBindingAccessReadOnly, "invalid vertex output");
        stride = output.bufferDataSize;
        for (MTLStructMember* member in output.bufferStructType.members)
            std::cerr << member.name.UTF8String << "=" << member.offset << ' ';
    }
    require_binding(stride && stride <= 4096 && (!test || stride == 16), "unknown output stride");
    std::cerr << "stride=" << stride << " " << describe(plan) << '\n';
    if (!test && !directory) return;
    if (test) require_binding(reflection.bindings.count == 1, "expected output-only ballot fixture");
    auto inputs = resources(device,plan,path,test ? "." : directory);
    const unsigned groups = timing ? 1024 : 1;
    const unsigned lanes = 64*groups;
    auto output = [device newBufferWithLength:stride*lanes options:MTLResourceStorageModeShared];
    auto queue = [device newCommandQueue];
    require_binding(queue && output,"allocation failed");
    std::vector<double> samples;
    for (unsigned pass = 0; pass < (timing ? 34u : 1u); ++pass) @autoreleasepool {
        std::memset(output.contents,0xff,output.length);
        auto cmd = [queue commandBuffer];
        auto encoder = [cmd computeCommandEncoder];
        require_binding(encoder != nil,"missing encoder");
        [encoder setComputePipelineState:pipeline];
        [encoder setStageInRegion:MTLRegionMake1D(0,lanes)];
        bridge::bind(plan,inputs,encoder);
        [encoder setBuffer:output offset:0 atIndex:28];
        [encoder dispatchThreadgroups:MTLSizeMake(groups,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [encoder endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        require_binding(cmd.status == MTLCommandBufferStatusCompleted,"dispatch failed");
        check_faults(plan,inputs);
        if (test) {
            for (unsigned i=0; i<lanes; ++i) {
                std::array<float,4> expected{float(i%64),32,31,27};
                require_binding(!std::memcmp(static_cast<char*>(output.contents)+i*stride,expected.data(),16),
                                "wave64 ballot mismatch");
            }
        } else {
            auto bytes = static_cast<const unsigned char*>(output.contents);
            require_binding(std::any_of(bytes,bytes+output.length,[](auto b){return b != 0xff;}),
                            "no vertex writes");
            std::cout.write(static_cast<char*>(output.contents),output.length);
            require_binding(bool(std::cout),"readback write failed");
        }
        if (timing && pass >= 3) {
            require_binding(cmd.GPUEndTime > cmd.GPUStartTime,"GPU timestamps unavailable");
            samples.push_back((cmd.GPUEndTime-cmd.GPUStartTime)*1e6);
        }
    }
    if (timing) {
        std::sort(samples.begin(),samples.end());
        std::cout << device.name.UTF8String << " lanes=" << lanes << " samples=" << samples.size()
                  << " gpu_us_p50=" << samples[15] << " gpu_us_p95=" << samples[29] << '\n';
    }
}
}
int archive_wave_main(int argc,char** argv) {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        if (argc < 2 || argc > 3) {
            std::cerr << "wave_dispatch module.spv [directory] | --self-test|--measure vertex_ballot.spv\n";
            return 2;
        }
        try {
            const bool timing = std::string_view(argv[1]) == "--measure";
            const bool test = timing || std::string_view(argv[1]) == "--self-test";
            if (test && argc != 3) return 2;
            run(device,test ? argv[2] : argv[1],argc == 3 ? argv[2] : nullptr,test,timing);
            return 0;
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
            return 1;
        }
    }
}

#ifndef PS5_ARCHIVE_SPIRV
int main(int argc, char** argv) { return archive_wave_main(argc,argv); }
#endif
