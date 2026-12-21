#pragma once
#include "metal_stage.hpp"
#include "bridge_bindings.hpp"
#include <span>
#include <type_traits>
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
    bool depth = false;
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
    compiler.update_active_builtins();
    const bool depth = compiler.has_active_builtin(spv::BuiltInFragDepth,spv::StorageClassOutput);
    const bool store = !res.storage_images.empty();
    require_binding(unsigned(count != 0) + depth + store == 1 && count <= 8,
                    "expected color, depth or image output");
    if (store)
        require_binding(compiler.has_active_builtin(spv::BuiltInFragCoord,spv::StorageClassInput),
                        "storage output requires pixel coordinates");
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
    return {fn,plan,targets,!vertex && !targets && plan.image_output < 0};
}

constexpr unsigned extent = 8;
using Readback = std::array<float,extent*extent*4>;
template<class T = float>
inline std::vector<T> execute_pixels(id<MTLDevice> device, const Stage& vs, const Bindings& vb,
                        const Stage& ps, const Bindings& pb) {
    static_assert(std::is_same_v<T,float> || std::is_same_v<T,Readback>);
    if constexpr (std::is_same_v<T,Readback>)
        require_binding(ps.targets != 0, "expected color targets");
    require_binding(vs.plan.vertex && !ps.plan.vertex, "invalid stage pair");
    validate(vs.plan,vb,device);
    validate(ps.plan,pb,device);
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = vs.function;
    desc.fragmentFunction = ps.function;
    const bool store = ps.plan.image_output >= 0;
    require_binding(unsigned(ps.targets != 0) + store + ps.depth == 1 && ps.targets <= 8,
                    "invalid target count");
    if (ps.depth) desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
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
    id<MTLTexture> image = nil;
    id<MTLBuffer> depth = nil;
    id<MTLDepthStencilState> depthState = nil;
    if (ps.depth) {
        td.pixelFormat = MTLPixelFormatDepth32Float;
        td.storageMode = MTLStorageModePrivate;
        pass.depthAttachment.texture = [device newTextureWithDescriptor:td];
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.clearDepth = 1;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        auto ds = [MTLDepthStencilDescriptor new];
        ds.depthWriteEnabled = YES;
        ds.depthCompareFunction = MTLCompareFunctionAlways;
        depthState = [device newDepthStencilStateWithDescriptor:ds];
        depth = [device newBufferWithLength:extent*extent*sizeof(float) options:MTLResourceStorageModeShared];
        require_binding(depth && depthState && pass.depthAttachment.texture, "depth allocation failed");
    } else if (store) {
        pass.renderTargetWidth = pass.renderTargetHeight = extent;
        pass.defaultRasterSampleCount = 1;
        td.usage = MTLTextureUsageShaderWrite;
        image = [device newTextureWithDescriptor:td];
        require_binding(image != nil, "storage allocation failed");
        const Readback clear{};
        [image replaceRegion:MTLRegionMake2D(0,0,extent,extent) mipmapLevel:0
                   withBytes:clear.data() bytesPerRow:extent*4*sizeof(float)];
    }
    auto queue = [device newCommandQueue];
    auto cmd = [queue commandBuffer];
    require_binding(cmd != nil, "allocation failed");
    auto enc = [cmd renderCommandEncoderWithDescriptor:pass];
    require_binding(enc != nil, "encoder failed");
    [enc setRenderPipelineState:state];
    if (ps.depth) [enc setDepthStencilState:depthState];
    if (store) [enc setFragmentTexture:image atIndex:ps.plan.image_output];
    bind(vs.plan,vb,enc);
    bind(ps.plan,pb,enc);
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (ps.depth) {
        // Metal depth attachments require private storage. Read back the
        // actual depth plane to shared memory in the same command buffer.
        auto blit = [cmd blitCommandEncoder];
        require_binding(blit != nil, "depth transfer unavailable");
        [blit copyFromTexture:pass.depthAttachment.texture sourceSlice:0 sourceLevel:0
             sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(extent,extent,1)
             toBuffer:depth destinationOffset:0 destinationBytesPerRow:extent*sizeof(float)
             destinationBytesPerImage:extent*extent*sizeof(float)];
        [blit endEncoding];
    }
    [cmd commit];
    [cmd waitUntilCompleted];
    require_binding(cmd.status == MTLCommandBufferStatusCompleted, "Metal execution failed");
    if (ps.depth) {
        const auto* data = static_cast<const float*>(depth.contents);
        if constexpr (std::is_same_v<T,float>) return {data,data+extent*extent};
        else throw std::runtime_error("unexpected depth output");
    }
    const unsigned planes = store ? 1 : ps.targets;
    std::vector<T> result(planes * (std::is_same_v<T,float> ? extent*extent*4 : 1));
    for (unsigned i = 0; i < planes; ++i) {
        auto source = store ? image : pass.colorAttachments[i].texture;
        float* dst;
        if constexpr (std::is_same_v<T,float>) dst = result.data()+i*extent*extent*4;
        else dst = result[i].data();
        [source getBytes:dst bytesPerRow:extent*4*sizeof(float)
              fromRegion:MTLRegionMake2D(0,0,extent,extent) mipmapLevel:0];
    }
    return result;
}

// Existing color callers retain the array-of-planes interface.
inline std::vector<Readback> execute(id<MTLDevice> device, const Stage& vs, const Bindings& vb,
                                     const Stage& ps, const Bindings& pb) {
    return execute_pixels<Readback>(device,vs,vb,ps,pb);
}
}
