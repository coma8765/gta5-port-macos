#pragma once
#include "metal_stage.hpp"
#include "bridge_bindings.hpp"
#include <span>
#include "uniform_vote.hpp"

namespace bridge {
// Only trusted, validated modules. Reject guest address dereferences and
// wave-dependent paths before building a native triangle pipeline.
inline void check_draw_profile(std::span<const uint32_t> words) {
    bool logical = false, subgroup = false;
    for (size_t i = 5; i < words.size();) {
        const auto count = words[i] >> 16;
        const auto op = spv::Op(words[i] & 65535);
        require_binding(count && count <= words.size()-i, "bad SPIR-V instruction");
        if (op == spv::OpMemoryModel)
            logical = count == 3 && words[i+1] == spv::AddressingModelLogical;
        if (op == spv::OpCapability && count == 2) {
            auto cap = words[i+1];
            subgroup |= cap >= spv::CapabilityGroupNonUniform && cap <= spv::CapabilityGroupNonUniformQuad;
            require_binding(cap != spv::CapabilityPhysicalStorageBufferAddresses, "physical addressing");
        }
        i += count;
    }
    require_binding(logical, "expected logical addressing");
    require_binding(!subgroup || uniform_vote_safe(words), "requires wave execution");
}

struct Stage {
    id<MTLFunction> function;
    Plan plan;
    unsigned targets;
};

inline unsigned require_interface(spirv_cross::CompilerMSL& compiler, bool vertex) {
    const auto model = vertex ? spv::ExecutionModelVertex : spv::ExecutionModelFragment;
    require_binding(compiler.get_execution_model() == model &&
                    compiler.get_specialization_constants().empty(), "stage or specialization mismatch");
    const auto res = compiler.get_shader_resources(compiler.get_active_interface_variables());
    if (vertex) {
        require_binding(res.stage_inputs.empty(), "vertex fetch layout required");
        return 0;
    }
    const unsigned count = res.stage_outputs.size();
    require_binding(count && count <= 8, "expected 1..8 color outputs");
    unsigned used = 0;
    for (const auto& r : res.stage_outputs) {
        const auto& type = compiler.get_type(r.type_id);
        const auto loc = compiler.get_decoration(r.id,spv::DecorationLocation);
        require_binding(compiler.has_decoration(r.id,spv::DecorationLocation) &&
                        loc < count && !(used & (1u << loc)) &&
                        !compiler.has_decoration(r.id,spv::DecorationIndex) &&
                        type.basetype == spirv_cross::SPIRType::Float && type.vecsize == 4 &&
                        type.columns == 1 && type.array.empty(), "expected contiguous float4 MRTs");
        used |= 1u << loc;
    }
    return count;
}

inline Stage prepare(id<MTLDevice> device, std::vector<uint32_t> words, bool vertex) {
    check_draw_profile(words);
    spirv_cross::CompilerMSL compiler(words);
    auto targets = require_interface(compiler,vertex);
    auto fn = lower(device,compiler);
    auto plan = reflect(compiler,words);
    require_binding(!plan.kernel, "vertex kernel requires separate dispatch");
    return {fn,plan,targets};
}

constexpr unsigned extent = 8;
using Readback = std::array<float,extent*extent*4>;
inline std::vector<Readback> execute(id<MTLDevice> device, const Stage& vs, const Bindings& vb,
                        const Stage& ps, const Bindings& pb) {
    require_binding(vs.plan.vertex && !ps.plan.vertex, "invalid stage pair");
    validate(vs.plan,vb,device);
    validate(ps.plan,pb,device);
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = vs.function;
    desc.fragmentFunction = ps.function;
    require_binding(ps.targets && ps.targets <= 8, "invalid target count");
    for (unsigned i = 0; i < ps.targets; ++i)
        desc.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA32Float;
    NSError* error = nil;
    auto state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!state) throw std::runtime_error(error.localizedDescription.UTF8String);
    auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                               width:extent height:extent mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget;
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    for (unsigned i = 0; i < ps.targets; ++i) {
        auto color = pass.colorAttachments[i];
        color.texture = [device newTextureWithDescriptor:td];
        require_binding(color.texture != nil, "target allocation failed");
        color.loadAction = MTLLoadActionClear;
        color.clearColor = MTLClearColorMake(0,0,0,0);
        color.storeAction = MTLStoreActionStore;
    }
    auto queue = [device newCommandQueue];
    auto cmd = [queue commandBuffer];
    require_binding(cmd != nil, "allocation failed");
    auto enc = [cmd renderCommandEncoderWithDescriptor:pass];
    require_binding(enc != nil, "encoder failed");
    [enc setRenderPipelineState:state];
    bind(vs.plan,vb,enc);
    bind(ps.plan,pb,enc);
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    require_binding(cmd.status == MTLCommandBufferStatusCompleted, "Metal execution failed");
    std::vector<Readback> result(ps.targets);
    for (unsigned i = 0; i < ps.targets; ++i)
        [pass.colorAttachments[i].texture getBytes:result[i].data() bytesPerRow:extent*4*sizeof(float)
          fromRegion:MTLRegionMake2D(0,0,extent,extent) mipmapLevel:0];
    return result;
}
}
