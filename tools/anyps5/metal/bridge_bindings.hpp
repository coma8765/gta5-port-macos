#pragma once
#import <Metal/Metal.h>
#include "spirv_msl.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <stdexcept>
#include <string>

namespace bridge {
// Inputs are full, zero-offset views indexed by the final Metal ABI.
// The caller owns the output and indirect arguments of a vertex kernel.
struct Bindings {
    std::array<id<MTLBuffer>,31> buffers{};
    std::array<id<MTLTexture>,128> textures{};
    std::array<id<MTLSamplerState>,16> samplers{};
    // For dynamic sample selectors the replay caller must establish an
    // exclusive upper bound from the actual selector input. Zero is unknown.
    unsigned verified_sample_limit{};
};
struct Plan {
    std::array<size_t,31> bytes{};
    std::array<bool,128> textures{};
    std::array<MTLTextureType,128> texture_types = [] {
        std::array<MTLTextureType,128> types;
        types.fill(MTLTextureType2D);
        return types;
    }();
    std::array<bool,16> samplers{};
    int size_table = -1;
    bool vertex{}, kernel{};
    std::array<bool,31> runtime{};
    int push = -1, data = -1;
    unsigned minimum_samples{};
    bool dynamic_samples{};
};

inline void require_binding(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

// Pinned registration modules access shader_data without OpArrayLength.
// Accept only direct constant word loads. Audit all uses of each resulting
// pointer, rejecting aliases, stores, atomics and dynamic offsets. The words
// must be the original, validated module used to construct this compiler.
inline size_t data_bytes(std::span<const uint32_t> words, uint32_t root) {
    require_binding(words.size() >= 5 && words[0] == 0x07230203 && root && root < words[3],
                    "missing shader_data module");
    auto visit = [&](auto inspect) {
        for (size_t pos = 5; pos < words.size();) {
            const unsigned count = words[pos] >> 16;
            require_binding(count && count <= words.size()-pos, "invalid instruction size");
            inspect(spv::Op(words[pos] & 65535), words.subspan(pos+1,count-1));
            pos += count;
        }
    };
    std::unordered_set<uint32_t> types, pointers;
    bool loaded = false;
    std::unordered_map<uint32_t,uint32_t> constants;
    size_t bytes = 0;
    bool declared = false;
    visit([&](spv::Op op, auto x) {
        if (op == spv::OpTypeInt && x.size() == 3 && x[1] == 32 && x[2] == 0)
            types.insert(x[0]);
        if (op == spv::OpConstant && x.size() == 3 && types.contains(x[0]))
            constants.emplace(x[1],x[2]);
        if (op == spv::OpVariable && x.size() == 3 && x[1] == root && x[2] == spv::StorageClassStorageBuffer)
            declared = true;
        if (op != spv::OpAccessChain || x.size() < 3 || x[2] != root) return;
        require_binding(x.size() == 5 && constants.contains(x[3]) && constants.at(x[3]) == 0 &&
                        constants.contains(x[4]) && constants.at(x[4]) < UINT32_MAX/4,
                        "nonconstant shader_data index");
        bytes = std::max(bytes, (size_t(constants.at(x[4]))+1)*4);
        pointers.insert(x[1]);
    });
    require_binding(declared && bytes, "missing shader_data loads");
    visit([&](spv::Op op, auto x) {
        if (op == spv::OpName || op == spv::OpDecorate || op == spv::OpConstant) return;
        for (unsigned j = 0; j < x.size(); ++j) {
            // Operand positions are zero-based after the instruction header.
            // Literal capability, scalar width, extended opcode and image
            // operands mask can equal an ID. Still inspect all ID operands.
            if ((op == spv::OpEntryPoint && j == 0) ||
                (op == spv::OpTypeVector && j == 2) ||
                (op == spv::OpCapability && j == 0) ||
                (op == spv::OpTypeInt && j == 1) ||
                (op == spv::OpExtInst && j == 3) ||
                (op == spv::OpImageFetch && j == 4)) continue;
            if (x[j] == root) {
                require_binding((op == spv::OpVariable && j == 1) ||
                                (op == spv::OpAccessChain && j == 2),
                                "unexpected shader_data use");
            } else if (pointers.contains(x[j])) {
                if (op == spv::OpAccessChain && j == 1) continue;
                require_binding(op == spv::OpLoad && x.size() == 3 && j == 2 && types.contains(x[0]),
                                "unexpected shader_data pointer use");
                loaded = true;
            }
        }
    });
    // Dead access chains still contribute to the conservative byte bound.
    // Every actual pointer use above must be a plain word load.
    require_binding(loaded, "unused shader_data block");
    return bytes;
}

// Call after compile(). The final automatic indices can differ from
// decoration bindings and arrays expand into consecutive Metal slots.
inline Plan reflect(spirv_cross::CompilerMSL& compiler, std::span<const uint32_t> module = {}) {
    const auto model = compiler.get_execution_model();
    Plan p;
    p.vertex = model == spv::ExecutionModelVertex;
    require_binding(p.vertex || model == spv::ExecutionModelFragment, "unsupported stage");
    const auto& options = compiler.get_msl_options();
    p.kernel = p.vertex && options.vertex_for_tessellation;
    const auto res = compiler.get_shader_resources(compiler.get_active_interface_variables());
    require_binding(res.sampled_images.empty() && res.storage_images.empty() &&
                    res.subpass_inputs.empty() && res.atomic_counters.empty() &&
                    res.acceleration_structures.empty() && res.tensors.empty() &&
                    res.gl_plain_uniforms.empty() && res.shader_record_buffers.empty() &&
                    res.push_constant_buffers.size() <= 1 && !options.argument_buffers &&
                    !compiler.needs_swizzle_buffer() && !compiler.needs_view_mask_buffer() &&
                    !compiler.needs_dispatch_base_buffer() && !compiler.needs_patch_output_buffer() &&
                    (p.kernel || !compiler.needs_output_buffer()), "unsupported binding ABI");
    if (compiler.needs_buffer_size_buffer()) {
        require_binding(options.buffer_size_buffer_index < p.bytes.size(), "invalid size table index");
        p.size_table = int(options.buffer_size_buffer_index);
    }
    auto reserved = [&](unsigned slot) {
        return p.kernel && (slot == options.shader_output_buffer_index ||
                            slot == options.indirect_params_buffer_index);
    };
    require_binding(p.size_table < 0 || !reserved(p.size_table), "kernel size table collision");

    using spirv_cross::SPIRType;
    auto slots = [&](const auto& r, unsigned limit, auto apply) {
        const auto& type = compiler.get_type(r.type_id);
        unsigned count = 1;
        if (!type.array.empty()) {
            require_binding(type.array.size() == 1 && type.array_size_literal[0] && type.array[0],
                            "unsupported descriptor array");
            count = type.array[0];
        }
        const auto index = compiler.get_automatic_msl_resource_binding(r.id);
        require_binding(index < limit && count <= limit-index &&
                        compiler.get_automatic_msl_resource_binding_secondary(r.id) == UINT32_MAX,
                        "invalid Metal resource index");
        for (unsigned i = 0; i < count; ++i) apply(index + i);
    };
    auto buffer = [&](const auto& r, bool push) {
        const auto& block = compiler.get_type(r.base_type_id);
        require_binding(block.member_types.size() == 1, "unsupported buffer block");
        const auto& words = compiler.get_type(block.member_types[0]);
        require_binding(words.basetype == SPIRType::UInt && words.width == 32 &&
                        words.vecsize == 1 && words.columns == 1 && words.array.size() == 1 &&
                        words.array_size_literal[0] && !compiler.type_struct_member_offset(block,0) &&
                        compiler.type_struct_member_array_stride(block,0) == 4, "expected uint word array");
        const bool runtime = words.array[0] == 0;
        // RuntimeAbi v14: ShaderData is binding 62 plus 65 per stage.
        const bool data = !push && compiler.get_name(r.id) == "shader_data";
        if (data) {
            require_binding(runtime && compiler.get_type(r.type_id).array.empty() &&
                            compiler.has_decoration(r.id,spv::DecorationDescriptorSet) &&
                            compiler.get_decoration(r.id,spv::DecorationDescriptorSet) == (p.vertex ? 0u : 1u) &&
                            compiler.get_decoration(r.id,spv::DecorationBinding) == (p.vertex ? 62u : 127u),
                            "unexpected shader_data ABI");
        }
        require_binding(data || !runtime || (!push && p.size_table >= 0 && compiler.buffer_requires_array_length(r.id)),
                        "runtime buffer lacks array length");
        const size_t minimum = data ? data_bytes(module,r.id) :
                               runtime ? 4 : compiler.get_declared_struct_size(block);
        require_binding(minimum && minimum <= UINT32_MAX, "invalid declared buffer size");
        slots(r, p.bytes.size(), [&](unsigned slot) {
            require_binding(!p.bytes[slot] && !reserved(slot) && int(slot) != p.size_table,
                            "buffer collision at " + std::to_string(slot));
            if (push) {
                require_binding(p.push < 0, "push constant array");
                p.push = int(slot);
            }
            if (data) {
                require_binding(p.data < 0 && p.push < 0, "duplicate shader_data");
                p.data = int(slot);
            }
            p.bytes[slot] = minimum;
            p.runtime[slot] = runtime && !data;
        });
    };
    for (const auto& r : res.push_constant_buffers) buffer(r,true);
    for (const auto& r : res.storage_buffers) buffer(r,false);
    for (const auto& r : res.uniform_buffers) buffer(r,false);
    for (const auto& r : res.separate_images) {
        const auto& image = compiler.get_type(r.type_id).image;
        // Descriptor array length and per-descriptor image layers are
        // independent. All expanded slots have the same reflected shape.
        require_binding(!image.depth && (!image.ms || (image.dim == spv::Dim2D && !image.arrayed)) &&
                        (image.dim == spv::Dim2D || (image.dim == spv::Dim3D && !image.arrayed)) &&
                        compiler.get_type(image.type).basetype == SPIRType::Float,
                        "unsupported sampled image shape");
        if (image.ms) p.minimum_samples = 2;
        const auto type = image.ms ? MTLTextureType2DMultisample :
                          image.dim == spv::Dim3D ? MTLTextureType3D :
                          image.arrayed ? MTLTextureType2DArray : MTLTextureType2D;
        slots(r, p.textures.size(), [&](unsigned i) {
            require_binding(!p.textures[i], "texture collision");
            p.textures[i] = true;
            p.texture_types[i] = type;
        });
    }
    for (const auto& r : res.separate_samplers) {
        slots(r, p.samplers.size(), [&](unsigned i) {
            require_binding(!p.samplers[i], "sampler collision");
            p.samplers[i] = true;
        });
    }
    if (p.minimum_samples) {
        // All multisampled inputs must accommodate every statically selected
        // sample in the stage. Never infer the supplied count from a shader.
        require_binding(module.size() >= 5, "MSAA sample analysis needs original module");
        std::unordered_map<uint32_t,uint32_t> constants;
        for (size_t i = 5; i < module.size();) {
            unsigned n = module[i] >> 16;
            require_binding(n && n <= module.size()-i, "invalid MSAA instruction");
            auto opcode = spv::Op(module[i] & 65535);
            if (opcode == spv::OpConstant && n == 4) constants[module[i+2]] = module[i+3];
            if (opcode == spv::OpImageFetch && n >= 6 && (module[i+5] & spv::ImageOperandsSampleMask)) {
                require_binding(n == 7 && module[i+5] == spv::ImageOperandsSampleMask,
                                "unsupported MSAA fetch operands");
                auto value = constants.find(module[i+6]);
                if (value == constants.end()) p.dynamic_samples = true;
                else {
                    require_binding(value->second < 32, "invalid MSAA sample");
                    p.minimum_samples = std::max(p.minimum_samples, value->second + 1);
                }
            }
            i += n;
        }
    }
    return p;
}

inline std::string describe(const Plan& p) {
    std::string text = p.kernel ? "vertex-kernel" : p.vertex ? "vertex" : "fragment";
    for (int i = 0; i < int(p.bytes.size()); ++i) {
        if (!p.bytes[i]) continue;
        text += (i == p.push ? " push" : i == p.data ? " data" : " buffer") + std::to_string(i) + ">=" +
                std::to_string(p.bytes[i]) + (p.runtime[i] ? "+4n" : "");
    }
    if (p.size_table >= 0) text += " lengths" + std::to_string(p.size_table);
    for (unsigned i = 0; i < p.textures.size(); ++i)
        if (p.textures[i]) {
            text += " texture" + std::to_string(i);
            if (p.texture_types[i] == MTLTextureType2DArray) text += "[2d-array]";
            if (p.texture_types[i] == MTLTextureType3D) text += "[3d]";
            if (p.texture_types[i] == MTLTextureType2DMultisample)
                text += "[ms>=" + std::to_string(p.minimum_samples) +
                        (p.dynamic_samples ? ",dynamic]" : "]");
        }
    for (unsigned i = 0; i < p.samplers.size(); ++i)
        if (p.samplers[i]) text += " sampler" + std::to_string(i);
    return text;
}

// Supply the logical byte length, without allocator padding. ArrayLength
// is a compiler ABI requirement. Its presence alone does not prove that
// every access in arbitrary SPIR-V is guarded. Use verified modules only.
inline std::array<uint32_t,31> validate(const Plan& p, const Bindings& b, id<MTLDevice> device = nil) {
    std::array<uint32_t,31> lengths{};
    for (unsigned i = 0; i < p.bytes.size(); ++i) {
        if (!p.bytes[i]) continue;
        auto buffer = b.buffers[i];
        require_binding(buffer && (!device || buffer.device == device) &&
                        buffer.storageMode == MTLStorageModeShared &&
                        buffer.length >= p.bytes[i] && buffer.length <= UINT32_MAX &&
                        !(buffer.length % 4), "invalid shared buffer " + std::to_string(i));
        lengths[i] = uint32_t(buffer.length);
    }
    for (unsigned i = 0; i < p.textures.size(); ++i) {
        if (!p.textures[i]) continue;
        auto t = b.textures[i];
        if (p.texture_types[i] == MTLTextureType2DMultisample) {
            require_binding(t.sampleCount >= p.minimum_samples && t.sampleCount > 1 &&
                            (!p.dynamic_samples || (b.verified_sample_limit &&
                             b.verified_sample_limit <= t.sampleCount)), "unverified MSAA sample range");
        } else require_binding(t.sampleCount == 1, "unexpected sample count");
        require_binding(t && (!device || t.device == device) && t.textureType == p.texture_types[i] &&
                        (t.usage == MTLTextureUsageUnknown || (t.usage & MTLTextureUsageShaderRead)) &&
                        (t.pixelFormat == MTLPixelFormatRGBA8Unorm || t.pixelFormat == MTLPixelFormatBGRA8Unorm ||
                         t.pixelFormat == MTLPixelFormatRGBA16Float || t.pixelFormat == MTLPixelFormatRGBA32Float ||
                         t.pixelFormat == MTLPixelFormatR8Unorm || t.pixelFormat == MTLPixelFormatR32Float),
                        "invalid sampled texture " + std::to_string(i));
    }
    for (unsigned i = 0; i < p.samplers.size(); ++i)
        if (p.samplers[i])
            require_binding(b.samplers[i] && (!device || b.samplers[i].device == device),
                            "invalid sampler " + std::to_string(i));
    return lengths;
}

// Diagnostic input provisioning only. Render actual sample-major RGBA8
// planes with a per-sample fragment invocation. A captured GPU texture can
// be bound directly instead, without this staging pass.
inline id<MTLTexture> upload_samples(id<MTLDevice> device, id<MTLBuffer> planes,
                                     unsigned extent, unsigned samples) {
    require_binding(extent && extent <= 16384 && (samples == 2 || samples == 4 || samples == 8) &&
                    [device supportsTextureSampleCount:samples] && planes.device == device &&
                    planes.storageMode == MTLStorageModeShared &&
                    planes.length == size_t(extent)*extent*4*samples, "invalid MSAA planes");
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                  width:extent height:extent mipmapped:NO];
    desc.textureType = MTLTextureType2DMultisample;
    desc.sampleCount = samples;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModeShared;
    auto texture = [device newTextureWithDescriptor:desc];
    require_binding(texture && texture.sampleCount == samples, "MSAA texture allocation failed");
    auto source = R"(#include <metal_stdlib>
using namespace metal;
vertex float4 cover(uint i [[vertex_id]]) {
    return float4(float2(i & 1u, i >> 1u) * 4.0f - 1.0f, 0.0f, 1.0f);
}
fragment float4 upload(float4 p [[position]], uint sample [[sample_id]],
                       const device uchar4* planes [[buffer(0)]], constant uint& side [[buffer(1)]]) {
    return float4(planes[(sample*side + uint(p.y))*side + uint(p.x)]) / 255.0f;
})";
    NSError* error = nil;
    auto lib = [device newLibraryWithSource:[NSString stringWithUTF8String:source] options:nil error:&error];
    if (!lib) throw std::runtime_error(error.localizedDescription.UTF8String);
    auto pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction = [lib newFunctionWithName:@"cover"];
    pipeline.fragmentFunction = [lib newFunctionWithName:@"upload"];
    pipeline.colorAttachments[0].pixelFormat = desc.pixelFormat;
    pipeline.rasterSampleCount = samples;
    auto state = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    if (!state) throw std::runtime_error(error.localizedDescription.UTF8String);
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    require_binding(encoder != nil, "MSAA encoder creation failed");
    [encoder setRenderPipelineState:state];
    [encoder setFragmentBuffer:planes offset:0 atIndex:0];
    [encoder setFragmentBytes:&extent length:sizeof(extent) atIndex:1];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    require_binding(commands.status == MTLCommandBufferStatusCompleted, "MSAA upload failed");
    return texture;
}

inline void bind(const Plan& p, const Bindings& b, id<MTLRenderCommandEncoder> encoder) {
    require_binding(encoder && !p.kernel, "invalid graphics encoder");
    auto lengths = validate(p,b,encoder.device);
    for (unsigned i = 0; i < p.bytes.size(); ++i) {
        if (!p.bytes[i]) continue;
        if (p.vertex) [encoder setVertexBuffer:b.buffers[i] offset:0 atIndex:i];
        else [encoder setFragmentBuffer:b.buffers[i] offset:0 atIndex:i];
    }
    for (unsigned i = 0; i < p.textures.size(); ++i) {
        if (!p.textures[i]) continue;
        if (p.vertex) [encoder setVertexTexture:b.textures[i] atIndex:i];
        else [encoder setFragmentTexture:b.textures[i] atIndex:i];
    }
    for (unsigned i = 0; i < p.samplers.size(); ++i) {
        if (!p.samplers[i]) continue;
        if (p.vertex) [encoder setVertexSamplerState:b.samplers[i] atIndex:i];
        else [encoder setFragmentSamplerState:b.samplers[i] atIndex:i];
    }
    if (p.size_table >= 0) {
        if (p.vertex) [encoder setVertexBytes:lengths.data() length:sizeof(lengths) atIndex:p.size_table];
        else [encoder setFragmentBytes:lengths.data() length:sizeof(lengths) atIndex:p.size_table];
    }
}

inline void bind(const Plan& p, const Bindings& b, id<MTLComputeCommandEncoder> encoder) {
    require_binding(encoder && p.kernel, "invalid kernel encoder");
    auto lengths = validate(p,b,encoder.device);
    for (unsigned i = 0; i < p.bytes.size(); ++i)
        if (p.bytes[i]) [encoder setBuffer:b.buffers[i] offset:0 atIndex:i];
    for (unsigned i = 0; i < p.textures.size(); ++i)
        if (p.textures[i]) [encoder setTexture:b.textures[i] atIndex:i];
    for (unsigned i = 0; i < p.samplers.size(); ++i)
        if (p.samplers[i]) [encoder setSamplerState:b.samplers[i] atIndex:i];
    if (p.size_table >= 0) [encoder setBytes:lengths.data() length:sizeof(lengths) atIndex:p.size_table];
}
} // namespace bridge
