#pragma once
#include "metal_stage.hpp"
#include "bridge_bindings.hpp"
#include <span>
#include <list>
#include <memory>
#include "../../../experiments/gpu/realtime_pipeline_archive.hpp"
#include <type_traits>
#include "uniform_vote.hpp"
#include "wave_quad.hpp"
#include "loop_masks.hpp"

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
    bool separate_quads = false;
    bool packed_quads = false;
    bool vertex_effects = false;
};

inline unsigned require_interface(spirv_cross::CompilerMSL& compiler, bool vertex, bool quad=false) {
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
    // A discard-only fragment has no color export. In quad diagnostics
    // read the surviving interpolated depth from the depth attachment.
    if (quad && !count && !depth && !store) return 0;
    require_binding((store != (count != 0 || depth)) && count <= 8,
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

inline bool prepare_draw_words(std::vector<uint32_t>& words, int quadBase, bool reference) {
    if (quadBase < 0) {
        check_draw_profile(words);
        return false;
    }
    const bool packed = !reference && independent_quads(words);
    words = wave_quad(words,quadBase,packed);
    if (packed) simplify_loop_masks(words);
    return packed;
}

inline std::string draw_source(spirv_cross::CompilerMSL& compiler, bool packed, int quadBase) {
    auto source = translate(compiler,false,quadBase<0 || packed);
    if (packed) {
        // wave_quad accepts only ballots and proven intra-quad shuffles.
        // All generated reductions must be quad-local in the packed pass.
        for (size_t pos=0; (pos=source.find("simd_",pos))!=std::string::npos; pos+=5) {
            const auto tail = std::string_view(source).substr(pos);
            if (tail.starts_with("simd_or(")) source.replace(pos,4,"quad");
            else require_binding(tail.starts_with("simd_is_helper_thread("), "unexpected subgroup operation");
        }
    }
    return source;
}

inline Stage prepare(id<MTLDevice> device, std::vector<uint32_t> words, bool vertex, int quadBase=-1,
                     bool reference=false) {
    const bool packed = prepare_draw_words(words,quadBase,reference);
    spirv_cross::CompilerMSL compiler(words);
    auto targets = require_interface(compiler,vertex,quadBase>=0);
    auto source = draw_source(compiler,packed,quadBase);
    auto fn = compile_source(device,compiler,source);
    auto plan = reflect(compiler,words);
    require_binding(quadBase<0 || plan.image_output<0, "wave quad image store unsupported");
    require_binding(!plan.kernel, "vertex kernel requires separate dispatch");
    const bool depth = !vertex && plan.image_output < 0 &&
                       (!targets || compiler.has_active_builtin(spv::BuiltInFragDepth,spv::StorageClassOutput));
    return {fn,plan,targets,depth,quadBase>=0 && !packed,packed,vertex && !independent_quads(words)};
}

inline id<MTLRenderPipelineState> draw_pipeline(id<MTLDevice> device, const Stage& vs, const Stage& ps,
        ps5::gpu::realtime_detail::PipelineArchive* archive = nullptr) {
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = vs.function;
    desc.fragmentFunction = ps.function;
    const bool store = ps.plan.image_output >= 0;
    require_binding((store != (ps.targets != 0 || ps.depth)) && ps.targets <= 8,
                    "invalid target count");
    if (ps.depth) desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    for (unsigned i = 0; i < ps.targets; ++i)
        desc.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA32Float;
    NSError* error = nil;
    auto state = archive ? archive->create(device,desc,&error)
                         : [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!state) throw std::runtime_error(error.localizedDescription.UTF8String);
    return state;
}

struct PreparedDraw {
    Stage vertex, fragment;
    id<MTLRenderPipelineState> pipeline;
};

// One owner per replay device. Keep the immutable pair and its fixed 8x8
// replay descriptor together. Resources and push values are always rebound.
class DrawCache {
    struct Entry {
        std::vector<uint32_t> vertex, fragment;
        int base;
        bool reference;
        std::shared_ptr<const PreparedDraw> draw;
    };
    id<MTLDevice> device;
    ps5::gpu::realtime_detail::PipelineArchive archive;
    std::list<Entry> recent;
    size_t words = 0;
public:
    explicit DrawCache(id<MTLDevice> dev, const char* input=nullptr, const char* output=nullptr)
        : device(dev) { archive.configure(device,input,output); }

    std::shared_ptr<const PreparedDraw> get(const std::vector<uint32_t>& vertex,
            const std::vector<uint32_t>& fragment, int base=-1, bool reference=false) {
        // A distinct pair can still reuse one or both compiled stages.
        // The wave profile only participates in fragment translation.
        const Stage* vertexHit = nullptr;
        const Stage* fragmentHit = nullptr;
        for (auto it=recent.begin(); it!=recent.end(); ++it) {
            const bool sameVertex = it->vertex==vertex;
            const bool sameFragment = it->base==base && it->reference==reference && it->fragment==fragment;
            if (sameVertex) vertexHit = &it->draw->vertex;
            if (sameFragment) fragmentHit = &it->draw->fragment;
            if (sameVertex && sameFragment) {
                recent.splice(recent.begin(),recent,it);
                return recent.front().draw;
            }
        }
        auto vs = vertexHit ? *vertexHit : prepare(device,vertex,true);
        auto ps = fragmentHit ? *fragmentHit : prepare(device,fragment,false,base,reference);
        auto state=draw_pipeline(device,vs,ps,&archive);
        auto draw=std::make_shared<const PreparedDraw>(PreparedDraw{std::move(vs),std::move(ps),state});
        const auto count=vertex.size()+fragment.size();
        constexpr size_t limit=(32u<<20)/sizeof(uint32_t);
        if (count<=limit) {
            while (recent.size()>=32 || words+count>limit) {
                words-=recent.back().vertex.size()+recent.back().fragment.size();
                recent.pop_back();
            }
            recent.push_front({vertex,fragment,base,reference,draw});
            words+=count;
        }
        return draw;
    }
};

constexpr unsigned extent = 8;
using Readback = std::array<float,extent*extent*4>;
template<class T = float>
inline std::vector<T> execute_pixels(id<MTLDevice> device, const Stage& vs, const Bindings& vb,
                        const Stage& ps, const Bindings& pb, bool clearSentinel = false,
                        const PreparedDraw* prepared = nullptr) {
    require_binding(!clearSentinel || ps.targets, "clear sentinel requires color targets");
    static_assert(std::is_same_v<T,float> || std::is_same_v<T,Readback>);
    if constexpr (std::is_same_v<T,Readback>)
        require_binding(ps.targets != 0 && !ps.depth, "expected color-only targets");
    require_binding(vs.plan.vertex && !ps.plan.vertex, "invalid stage pair");
    validate(vs.plan,vb,device);
    validate(ps.plan,pb,device);
    const bool store = ps.plan.image_output >= 0;
    if (prepared)
        require_binding(&prepared->vertex==&vs && &prepared->fragment==&ps &&
                        prepared->pipeline.device==device, "prepared pipeline mismatch");
    auto state = prepared ? prepared->pipeline : draw_pipeline(device,vs,ps);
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
        color.clearColor = clearSentinel ? MTLClearColorMake(0.25,0.5,0.75,1)
                                         : MTLClearColorMake(0,0,0,0);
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
    // The reference path isolates each quad with a scissor and attachment loads.
    const bool separate = ps.separate_quads || (ps.packed_quads && vs.vertex_effects);
    const unsigned step = separate ? 2 : extent;
    for (unsigned y=0; y<extent; y+=step) for (unsigned x=0; x<extent; x+=step) {
        if ((x || y) && ps.depth) pass.depthAttachment.loadAction = MTLLoadActionLoad;
        if (x || y) for (unsigned i=0; i<ps.targets; ++i)
            pass.colorAttachments[i].loadAction = MTLLoadActionLoad;
        auto enc = [cmd renderCommandEncoderWithDescriptor:pass];
        require_binding(enc != nil, "encoder failed");
        [enc setRenderPipelineState:state];
        if (ps.depth) [enc setDepthStencilState:depthState];
        if (store) [enc setFragmentTexture:image atIndex:ps.plan.image_output];
        bind(vs.plan,vb,enc);
        bind(ps.plan,pb,enc);
        if (separate) [enc setScissorRect:MTLScissorRect{x,y,2,2}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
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
    check_faults(vs.plan,vb);
    check_faults(ps.plan,pb);
    const unsigned planes = store ? 1 : ps.targets;
    // Flat readback appends depth after all RGBA planes.
    std::vector<T> result(std::is_same_v<T,float> ? (planes*4+unsigned(ps.depth))*extent*extent : planes);
    if constexpr (std::is_same_v<T,float>) {
        if (ps.depth)
            std::memcpy(result.data()+planes*4*extent*extent,depth.contents,extent*extent*sizeof(float));
    }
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
