#include "dense_fragment.hpp"
#include "cli_resources.hpp"
#include "loop_masks.hpp"
#include "quad_profile.hpp"
#include <cstring>

namespace {
using namespace bridge;
constexpr size_t tileBytes=64*16;
const char* fixture=R"(
#include <metal_stdlib>
using namespace metal;
inline uint4 spvSubgroupBallot(bool value)
{
    return uint4(as_type<uint2>((simd_vote::vote_t)simd_ballot(value)), 0, 0);
}
struct archive_main_in { float4 in_param_0 [[user(locn0)]]; };
struct archive_main_out { float4 out_mrt_0 [[color(0)]]; };
void _12(thread float4& input, thread float4& output, thread uint& index)
{
    uint4 _4 = spvSubgroupBallot(index == 30u || index == 61u);
    uint4 _5 = spvSubgroupBallot(index == 1u || index == 34u);
    uint sum = 0u;
    uint _6 = 0u;
    for (;;)
    {
        uint4 _7 = spvSubgroupBallot(index == _6 || index == _6 + 32u);
        sum += _7.x + _7.y;
        if (int(_6) < int(7u))
        {
            _6++;
            continue;
        }
        else
        {
            break;
        }
    }
    output = float4(float(_4.x),float(_4.y),float(_5.x + sum),float(_5.y) + float(index) - input.w);
}
fragment archive_main_out archive_main(archive_main_in in [[stage_in]], uint gl_SubgroupInvocationID [[thread_index_in_simdgroup]])
{
    archive_main_out out = {};
    bool gl_HelperInvocation = simd_is_helper_thread();
    _12(in.in_param_0, out.out_mrt_0, gl_SubgroupInvocationID);
    return out;
}
)";

void run(id<MTLDevice> device, const char* module, const char* directory, bool timing) {
    Plan plan;
    Bindings bindings;
    const bool test=!module;
    auto input=[device newBufferWithLength:tileBytes options:MTLResourceStorageModeShared];
    auto output=[device newBufferWithLength:tileBytes options:MTLResourceStorageModeShared];
    auto queue=[device newCommandQueue];
    require_binding(input && output && queue,"allocation failed");
    std::string source;
    if (test) {
        auto values=static_cast<float*>(input.contents);
        for (unsigned i=0;i<64;++i)
            values[4*i+3]=float((i&1) + ((i&8)>>2) + ((i&6)<<1) + (i&48));
        source=dense_source(fixture);
        bool rejected=false;
        try {
            dense_control({"if (lane == 0u)", "{", "uint4 _1 = spvSubgroupBallot(true);", "}"});
        } catch (const std::runtime_error&) { rejected=true; }
        require_binding(rejected,"divergent barrier accepted");
    } else {
        auto words=load_module(module);
        require_binding(independent_quads(words,true),"unsupported derivative or external store");
        for (size_t i=5;i<words.size();) {
            auto n=words[i]>>16;
            auto op=spv::Op(words[i]&65535);
            require_binding(n && n<=words.size()-i,"bad instruction");
            if (op==spv::OpMemoryModel)
                require_binding(n==3 && words[i+1]==spv::AddressingModelLogical,"physical addressing");
            if (op>=spv::OpGroupNonUniformElect && op<=spv::OpGroupNonUniformQuadSwap)
                require_binding(op==spv::OpGroupNonUniformBallot,"only ballots supported");
            i+=n;
        }
        simplify_loop_masks(words);
        spirv_cross::CompilerMSL compiler(words);
        source=dense_source(translate(compiler));
        plan=reflect(compiler,words);
        require_binding(!plan.vertex && !plan.bytes[28] && !plan.bytes[29] &&
                        plan.image_output<0 && plan.size_table!=28 && plan.size_table!=29,
                        "incompatible fragment ABI");
        bindings=resources(device,plan,module,directory);
        std::ifstream stream(fs::path(directory)/"fragment.varying.0",std::ios::binary|std::ios::ate);
        require_binding(stream.tellg()==tileBytes && stream.seekg(0).read(static_cast<char*>(input.contents),tileBytes),
                        "expected 8x8 float4 location zero");
    }
    plan.kernel=true;
    auto opts=[MTLCompileOptions new];
    opts.languageVersion=MTLLanguageVersion3_1;
    if (@available(macOS 15.0,*)) opts.mathMode=MTLMathModeSafe;
    else throw std::runtime_error("requires macOS 15");
    NSError* error=nil;
    auto lib=[device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()] options:opts error:&error];
    if (!lib) throw std::runtime_error(error.localizedDescription.UTF8String);
    auto fn=[lib newFunctionWithName:@"archive_main"];
    require_binding(fn && fn.functionType==MTLFunctionTypeKernel,"missing dense kernel");
    auto pipeline=[device newComputePipelineStateWithFunction:fn error:&error];
    require_binding(pipeline && pipeline.threadExecutionWidth==32 &&
                    pipeline.maxTotalThreadsPerThreadgroup>=64,"requires two SIMD32 groups");
    std::vector<double> samples;
    std::array<unsigned char,tileBytes> first{};
    for (unsigned pass=0;pass<(timing ? 24u : 1u);++pass) @autoreleasepool {
        std::memset(output.contents,0,tileBytes);
        auto cmd=[queue commandBuffer];
        auto encoder=[cmd computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        bridge::bind(plan,bindings,encoder);
        [encoder setBuffer:output offset:0 atIndex:28];
        [encoder setBuffer:input offset:0 atIndex:29];
        [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [encoder endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        require_binding(cmd.status==MTLCommandBufferStatusCompleted,"dispatch failed");
        check_faults(plan,bindings);
        if (!pass) std::memcpy(first.data(),output.contents,tileBytes);
        require_binding(!std::memcmp(first.data(),output.contents,tileBytes),"unstable readback");
        if (pass>=3) {
            require_binding(cmd.GPUEndTime>cmd.GPUStartTime,"missing GPU time");
            samples.push_back((cmd.GPUEndTime-cmd.GPUStartTime)*1e6);
        }
    }
    if (test) {
        const float expected[]{1073741824.f,536870912.f,512.f,4.f};
        for (unsigned i=0;i<64;++i)
            require_binding(!std::memcmp(first.data()+i*16,expected,16),"cross-SIMD vote mismatch");
    } else {
        std::cout.write(reinterpret_cast<char*>(first.data()),first.size());
        if (timing) {
            std::sort(samples.begin(),samples.end());
            std::cerr<<"dense GPU us n=21 p50="<<samples[10]<<" p95="<<samples[19]<<'\n';
        }
    }
}
}

int main(int argc, char** argv) try {
    @autoreleasepool {
        auto device=MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        if (argc==2 && std::string_view(argv[1])=="--self-test") run(device,nullptr,nullptr,false);
        else if (argc==3 || (argc==4 && std::string_view(argv[3])=="--timing"))
            run(device,argv[1],argv[2],argc==4);
        else throw std::runtime_error("expected fragment.spv resources [--timing]");
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr<<e.what()<<'\n';
    return 1;
}
