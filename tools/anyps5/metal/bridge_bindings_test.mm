#include "bridge_bindings.hpp"
#include "metal_stage.hpp"

#include <algorithm>
#include <iostream>

namespace {
using namespace bridge;
void check(bool ok) {
    if (!ok) throw std::runtime_error("unexpected binding test result");
}

void rejects(const Plan& plan, const Bindings& inputs) {
    try {
        validate(plan,inputs);
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("incomplete bindings were accepted");
}

Plan inspect(const char* file, unsigned size_table = 30) {
    auto words = load_module(file);
    spirv_cross::CompilerMSL compiler(words);
    spirv_cross::CompilerMSL::Options options;
    options.set_msl_version(3,1);
    options.buffer_size_buffer_index = size_table;
    compiler.update_active_builtins();
    options.vertex_for_tessellation = compiler.get_execution_model() == spv::ExecutionModelVertex &&
        compiler.has_active_builtin(spv::BuiltInSubgroupLocalInvocationId, spv::StorageClassInput);
    compiler.set_msl_options(options);
    compiler.compile();
    return reflect(compiler,words);
}

uint32_t draw_pixel(id<MTLDevice> device, spirv_cross::CompilerMSL& compiler,
                    const Bindings& inputs, MTLPixelFormat format,
                    std::span<const uint32_t> words = {}) {
    auto pipeline = [MTLRenderPipelineDescriptor new];
    auto source = @"#include <metal_stdlib>\nusing namespace metal;\n"
                  @"vertex float4 triangle(uint id [[vertex_id]]) {"
                  @"return float4(float2(id & 1u, id >> 1u) * 4.0f - 1.0f, 0.0f, 1.0f); }";
    auto library = [device newLibraryWithSource:source options:nil error:nil];
    pipeline.vertexFunction = [library newFunctionWithName:@"triangle"];
    pipeline.fragmentFunction = lower(device, compiler);
    pipeline.colorAttachments[0].pixelFormat = format;
    auto state = [device newRenderPipelineStateWithDescriptor:pipeline error:nil];
    check(state != nil);
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                  width:1 height:1 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModeShared;
    auto target = [device newTextureWithDescriptor:desc];
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:state];
    bridge::bind(reflect(compiler,words), inputs, encoder);
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    check(commands.status == MTLCommandBufferStatusCompleted);
    uint32_t length = 0;
    [target getBytes:&length bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
    return length;
}

// Assemble one OpImageFetch at coordinate (1,1,3). The third component
// selects a discrete array layer or a volume Z coordinate.
std::vector<uint32_t> fetch(bool volume, bool ms = false) {
    std::vector<uint32_t> words{spv::MagicNumber, 0x00010300, 0, 19, 0};
    auto emit = [&](spv::Op op, std::initializer_list<uint32_t> args) {
        words.push_back((uint32_t(args.size()+1) << 16) | op);
        words.insert(words.end(), args);
    };
    emit(spv::OpCapability, {spv::CapabilityShader});
    emit(spv::OpMemoryModel, {spv::AddressingModelLogical, spv::MemoryModelGLSL450});
    emit(spv::OpEntryPoint, {spv::ExecutionModelFragment, 14, 0x6e69616d, 0, 13});
    emit(spv::OpExecutionMode, {14, spv::ExecutionModeOriginUpperLeft});
    emit(spv::OpDecorate, {12, spv::DecorationDescriptorSet, 0});
    emit(spv::OpDecorate, {12, spv::DecorationBinding, 4});
    emit(spv::OpDecorate, {13, spv::DecorationLocation, 0});
    emit(spv::OpTypeVoid, {1});
    emit(spv::OpTypeFunction, {2,1});
    emit(spv::OpTypeFloat, {3,32});
    emit(spv::OpTypeVector, {4,3,4});
    emit(spv::OpTypeInt, {5,32,0});
    emit(spv::OpTypeVector, {6,5,ms ? 2u : 3u});
    emit(spv::OpTypeImage, {7,3,volume ? spv::Dim3D : spv::Dim2D,0,(volume || ms) ? 0u : 1u,ms ? 1u : 0u,1,0});
    emit(spv::OpTypePointer, {8,spv::StorageClassUniformConstant,7});
    emit(spv::OpTypePointer, {9,spv::StorageClassOutput,4});
    emit(spv::OpConstant, {5,10,1});
    emit(spv::OpConstant, {5,11,3});
    if (ms) emit(spv::OpConstantComposite, {6,18,10,10});
    else emit(spv::OpConstantComposite, {6,18,10,10,11});
    emit(spv::OpVariable, {8,12,spv::StorageClassUniformConstant});
    emit(spv::OpVariable, {9,13,spv::StorageClassOutput});
    emit(spv::OpFunction, {1,14,0,2});
    emit(spv::OpLabel, {15});
    emit(spv::OpLoad, {7,16,12});
    if (ms) emit(spv::OpImageFetch, {4,17,16,18,spv::ImageOperandsSampleMask,11});
    else emit(spv::OpImageFetch, {4,17,16,18});
    emit(spv::OpStore, {13,17});
    emit(spv::OpReturn, {});
    emit(spv::OpFunctionEnd, {});
    return words;
}

void check_images(id<MTLDevice> device) {
    Bindings inputs;
    for (bool volume : {false,true}) {
        auto words = fetch(volume);
        spirv_cross::CompilerMSL compiler(words);
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                      width:2 height:2 mipmapped:NO];
        desc.textureType = volume ? MTLTextureType3D : MTLTextureType2DArray;
        if (volume) desc.depth = 4;
        else desc.arrayLength = 4;
        desc.storageMode = MTLStorageModeShared;
        auto texture = [device newTextureWithDescriptor:desc];
        check(texture != nil);
        for (unsigned i = 0; i < 4; ++i) {
            uint32_t plane[] = {0,0,0,0xff008000u+i};
            [texture replaceRegion:MTLRegionMake3D(0,0,volume ? i : 0,2,2,1)
                       mipmapLevel:0 slice:volume ? 0 : i withBytes:plane
                       bytesPerRow:8 bytesPerImage:volume ? 16 : 0];
        }
        inputs.textures[0] = texture;
        check(draw_pixel(device,compiler,inputs,MTLPixelFormatRGBA8Unorm) == 0xff008003u);
        auto plan = reflect(compiler,words);
        check(plan.texture_types[0] == desc.textureType);
        plan.texture_types[0] = volume ? MTLTextureType2DArray : MTLTextureType3D;
        rejects(plan,inputs);
    }
}

void check_selectors() {
    std::array<uint32_t,2> map{0,0x32102310};
    check(sample_limit(map,1)==1 && sample_limit(map,3)==2 &&
          sample_limit(map,15)==4 && sample_limit(map,255)==4);
    for (uint32_t bad : {1u,0x7f800000u,0x7fc00000u}) {
        map[0] = bad;
        bool rejected = false;
        try { (void)sample_limit(map,1); }
        catch (const std::runtime_error&) { rejected = true; }
        check(rejected);
    }

    // A def-use slice of a dynamic image fetch. Exercise the proof in
    // isolation, without asking the compiler to optimize the selector.
    std::vector<uint32_t> words{spv::MagicNumber,0x00010300,0,26,0};
    auto emit = [&](spv::Op op, std::initializer_list<uint32_t> args) {
        words.push_back((uint32_t(args.size()+1) << 16) | op);
        words.insert(words.end(),args);
    };
    emit(spv::OpConstant,{1,2,0});
    emit(spv::OpConstant,{1,3,15});
    auto mask = words.size()-1;
    emit(spv::OpConstantComposite,{4,5,2,2,2,2});
    emit(spv::OpAccessChain,{7,8,9,2});
    emit(spv::OpLoad,{10,11,8});
    emit(spv::OpImageFetch,{12,13,11,14,spv::ImageOperandsLodMask,2});
    emit(spv::OpCompositeExtract,{15,16,13,0});
    emit(spv::OpBitcast,{1,17,16});
    emit(spv::OpCompositeConstruct,{4,18,17,17,17,17});
    emit(spv::OpPhi,{4,19,18,20,5,21});
    emit(spv::OpCompositeExtract,{1,22,19,0});
    emit(spv::OpBitwiseAnd,{1,23,3,22});
    emit(spv::OpImageFetch,{12,24,25,14,spv::ImageOperandsSampleMask,23});
    Plan plan{};
    plan.texture_types[6] = MTLTextureType2D;
    trace_selectors(plan,words,{{9,6}});
    check(plan.selectors[6]==1);
    words[mask] = 31;
    bool rejected = false;
    try { trace_selectors(plan,words,{{9,6}}); }
    catch (const std::runtime_error&) { rejected = true; }
    check(rejected);
}

void check_samples(id<MTLDevice> device) {
    if (![device supportsTextureSampleCount:4]) return;
    auto planes = [device newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
    check(planes != nil);
    auto data = static_cast<uint32_t*>(planes.contents);
    for (unsigned i = 0; i < 16; ++i) data[i] = 0xff800000u + i;
    Bindings inputs;
    inputs.textures[0] = upload_samples(device,planes,2,4);
    auto words = fetch(false,true);
    spirv_cross::CompilerMSL compiler(words);
    check(draw_pixel(device,compiler,inputs,MTLPixelFormatRGBA8Unorm,words) == data[15]);
    auto plan = reflect(compiler,words);
    check(plan.minimum_samples == 4 && !plan.dynamic_samples);
    plan.dynamic_samples = true;
    rejects(plan,inputs);
    inputs.verified_sample_limit = 5;
    rejects(plan,inputs);
    inputs.verified_sample_limit = 4;
    validate(plan,inputs);
    plan.minimum_samples = 8;
    rejects(plan,inputs);
}

void check_buffers(id<MTLDevice> device, Plan p, const char* file) {
    Bindings b;
    rejects(p,b);
    for (unsigned i = 0; i < 26; ++i)
        b.buffers[i] = [device newBufferWithLength:(i+1)*4 options:MTLResourceStorageModeShared];
    // The fragment fixture reads the length of the last expanded descriptor.
    spirv_cross::CompilerMSL compiler(load_module(file));
    check(draw_pixel(device, compiler, b, MTLPixelFormatR32Uint) == b.buffers[25].length/4);
    auto lengths = validate(p,b);
    for (unsigned i = 0; i < lengths.size(); ++i)
        check(lengths[i] == (i < 26 ? (i+1)*4 : 0));
    b.buffers[25] = [device newBufferWithLength:5 options:MTLResourceStorageModeShared];
    rejects(p,b);
    b.buffers[25] = nil;
    rejects(p,b);

    Plan fragment;
    fragment.bytes[0] = 128;
    fragment.textures[1] = true;
    fragment.samplers[2] = true;
    b = {};
    b.buffers[0] = [device newBufferWithLength:128 options:MTLResourceStorageModeShared];
    rejects(fragment,b);
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                  width:2 height:2 mipmapped:NO];
    b.textures[1] = [device newTextureWithDescriptor:desc];
    rejects(fragment,b);
    b.samplers[2] = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    check(validate(fragment,b)[0] == 128);
    desc.pixelFormat = MTLPixelFormatRGBA8Uint;
    b.textures[1] = [device newTextureWithDescriptor:desc];
    rejects(fragment,b);
    desc.pixelFormat = MTLPixelFormatRGBA8Unorm;
    b.textures[1] = [device newTextureWithDescriptor:desc];
    b.buffers[0] = [device newBufferWithLength:124 options:MTLResourceStorageModeShared];
    rejects(fragment,b);
}
}

int main(int argc, char** argv) try {
    if (argc < 2) return 2;
    @autoreleasepool {
        auto p = inspect(argv[1]);
        check(!p.vertex && p.size_table == 30 && std::count(p.runtime.begin(),p.runtime.end(),true) == 26);
        for (unsigned i = 0; i < 26; ++i) check(p.runtime[i] && p.bytes[i] == 4);
        bool collision = false;
        try { (void)inspect(argv[1],25); }
        catch (const std::runtime_error&) { collision = true; }
        check(collision);
        for (int i = 2; i < argc; ++i)
            std::cout << argv[i] << ' ' << describe(inspect(argv[i])) << '\n';
        check_selectors();
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        check_buffers(device,p,argv[1]);
        check_images(device);
        check_samples(device);
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
