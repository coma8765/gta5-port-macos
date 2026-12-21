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
    std::array<bool,128> depth_inputs{};
    std::array<MTLTextureType,128> texture_types = [] {
        std::array<MTLTextureType,128> types;
        types.fill(MTLTextureType2D);
        return types;
    }();
    std::array<bool,16> samplers{};
    int fault = -1, pages = -1, heap = -1;
    int size_table = -1;
    int image_output = -1;
    bool vertex{}, kernel{};
    std::array<bool,31> runtime{};
    int push = -1, data = -1;
    unsigned minimum_samples{};
    bool dynamic_samples{};
    // Each set bit marks a four-bit sample index read from an R32Float
    // texel's raw bits. Zero for all slots means no recognized selector.
    std::array<uint8_t,128> selectors{};
    int sample_count_word = -1;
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
                ((op == spv::OpTypeInt || op == spv::OpTypeFloat) && j == 1) ||
                (op == spv::OpExecutionMode && j >= 1) ||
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

// Recognize the registration backend's sample-map fetch, including the
// outlined image helper. Restrict accepted chains to exact word-preserving
// operations. A zero alternative from the inactive branch is always safe.
inline void trace_selectors(Plan& plan, std::span<const uint32_t> words,
                            const std::unordered_map<unsigned,unsigned>& slots) {
    using namespace spv;
    using Args = std::span<const uint32_t>;
    std::unordered_map<unsigned,Args> definitions;
    std::unordered_map<unsigned,std::vector<Args>> calls;
    std::unordered_map<unsigned,std::pair<unsigned,unsigned>> parameters;
    std::unordered_map<unsigned,unsigned> returns;
    std::vector<unsigned> selectors;
    std::unordered_map<unsigned,unsigned> block, incoming, fetch_blocks;
    std::unordered_map<unsigned,Args> branches;
    unsigned label = 0, push = 0;
    unsigned function = 0, parameter = 0;
    for (size_t i = 5; i < words.size();) {
        const unsigned n = words[i] >> 16;
        require_binding(n && n <= words.size()-i, "bad sample map instruction");
        auto inst = words.subspan(i,n);
        auto op = Op(inst[0] & 65535);
        i += n;
        switch (op) {
        case OpLabel: label = inst[1]; break;
        case OpVariable: if (inst[3] == StorageClassPushConstant) push = inst[2]; break;
        case OpBranch: ++incoming[inst[1]]; branches[label] = inst; break;
        case OpBranchConditional:
            ++incoming[inst[2]]; ++incoming[inst[3]]; branches[label] = inst; break;
        case OpSwitch:
            require_binding(n == 3, "unsupported sample control flow");
            ++incoming[inst[2]]; branches[label] = inst; break;
        case OpFunction: function = inst[2]; parameter = 0; break;
        case OpFunctionParameter: parameters[inst[2]] = {function,parameter++}; break;
        case OpReturnValue:
            if (!returns.emplace(function,inst[1]).second) returns[function] = 0;
            break;
        case OpFunctionCall: calls[inst[3]].push_back(inst); definitions[inst[2]] = inst; break;
        case OpImageFetch:
            if (n == 7 && inst[5] == ImageOperandsSampleMask) {
                selectors.push_back(inst[6]);
                fetch_blocks[inst[6]] = label;
            }
            definitions[inst[2]] = inst;
            if (op == OpPhi || op == OpSelect || op == OpSLessThan) block[inst[2]] = label;
            break;
        case OpAccessChain: case OpLoad: case OpCompositeExtract: case OpCompositeConstruct:
        case OpConstant: case OpConstantComposite: case OpPhi: case OpBitcast:
        case OpSelect: case OpIAdd: case OpSLessThan: case OpLogicalNot:
        case OpShiftLeftLogical: case OpShiftRightLogical:
        case OpBitwiseAnd: case OpBitFieldUExtract:
            definitions[inst[2]] = inst;
            if (op == OpPhi || op == OpSelect || op == OpSLessThan) block[inst[2]] = label;
            break;
        default: break;
        }
    }
    auto def = [&](unsigned id, Op expected, unsigned length) {
        auto it = definitions.find(id);
        require_binding(it != definitions.end() && it->second.size() == length &&
                        (it->second[0] & 65535) == expected, "unverified sample map definition");
        return it->second;
    };
    auto literal = [&](unsigned id) { return def(id,OpConstant,4)[3]; };
    auto is = [&](unsigned id, Op op) {
        auto it = definitions.find(id);
        return it != definitions.end() && (it->second[0] & 65535) == op;
    };
    // A depth reduction may iterate from sample one to the count encoded
    // in a descriptor word. Recognize only a guarded unit-stride induction
    // variable and the same lane predicate on the fetch and its selector.
    auto prove_loop = [&](unsigned id) {
        auto sel = def(id,OpSelect,6);
        auto phi = def(sel[4],OpPhi,7);
        auto add = def(phi[5],OpIAdd,5);
        auto head = branches[block[sel[4]]];
        require_binding(literal(phi[3]) == 1 && add[3] == sel[4] && literal(add[4]) == 1 &&
                        head.size() == 2, "unverified sample counter");
        auto guard = branches[head[1]];
        require_binding(guard.size() == 4 && incoming[head[1]] == 1 &&
                        guard[3] == block[id] && incoming[guard[3]] == 1, "unverified sample guard");
        auto condition = def(guard[1],OpLogicalNot,4);
        auto compare = def(condition[3],OpSLessThan,5);
        auto body = branches[guard[3]];
        require_binding(compare[3] == sel[4] && block[condition[3]] == head[1] &&
                        body.size() == 3 && incoming[body[2]] == 1, "unverified sample loop");
        auto active = branches[body[2]];
        require_binding(active.size() == 4 && active[1] == sel[3] &&
                        active[2] == fetch_blocks[id] && incoming[active[2]] == 1, "unverified sample predicate");
        auto count = def(compare[4],OpShiftLeftLogical,5);
        auto shift = def(count[4],OpShiftRightLogical,5);
        auto mask = def(shift[3],OpBitwiseAnd,5);
        auto load = def(mask[3],OpLoad,4);
        auto pointer = def(load[3],OpAccessChain,6);
        require_binding(literal(count[3]) == 1 && literal(shift[4]) == 16 &&
                        literal(mask[4]) == 0xf0000u && pointer[3] == push &&
                        literal(pointer[4]) == 0 && literal(pointer[5]) < 32, "unverified sample count encoding");
        plan.sample_count_word = int(literal(pointer[5]));
    };
    auto prove = [&](auto&& self, unsigned id, unsigned depth = 0) -> void {
        if (is(id,OpPhi)) {
            require_binding(depth < 4, "unsupported nested sample merge");
            auto phi = def(id,OpPhi,7);
            self(self,phi[3],depth+1);
            self(self,phi[5],depth+1);
            return;
        }

        unsigned source, shift;
        if (is(id,OpBitwiseAnd)) {
            auto mask = def(id,OpBitwiseAnd,5);
            require_binding(literal(mask[3]) == 15, "unverified sample mask");
            source = mask[4];
            shift = 0;
        } else {
            auto extract = def(id,OpBitFieldUExtract,6);
            source = extract[3];
            shift = literal(extract[4]);
            require_binding(shift < 32 && !(shift%4) && literal(extract[5]) == 4,
                            "unverified sample offset");
        }
        auto first = def(source,OpCompositeExtract,5);
        require_binding(!first[4], "expected red sample map");
        auto vector = first[3];
        if (is(vector,OpFunctionCall)) vector = returns[definitions.at(vector)[3]];
        auto phi = def(vector,OpPhi,7);
        auto fallback = def(phi[5],OpConstantComposite,7);
        require_binding(literal(fallback[3]) == 0, "nonzero sample fallback");
        auto build = def(phi[3],OpCompositeConstruct,7);
        auto bitcast = def(build[3],OpBitcast,4);
        auto red = def(bitcast[3],OpCompositeExtract,5);
        auto fetch = def(red[3],OpImageFetch,7);
        require_binding(!red[4] && fetch[5] == ImageOperandsLodMask && !literal(fetch[6]),
                        "unsupported sample map fetch");
        auto image = def(fetch[3],OpLoad,4);
        auto address = def(image[3],OpAccessChain,5);
        require_binding(slots.contains(address[3]) && !literal(address[4]), "unverified sample map slot");
        auto slot = slots.at(address[3]);
        require_binding(plan.texture_types[slot] == MTLTextureType2D, "expected 2D sample map");
        plan.selectors[slot] |= uint8_t(1u << (shift/4));
    };
    for (unsigned id : selectors) {
        if (is(id,OpConstant)) continue;
        if (is(id,OpSelect)) {
            require_binding(std::count_if(selectors.begin(),selectors.end(),
                            [&](unsigned x) { return !is(x,OpConstant); }) == 1,
                            "mixed sample selectors");
            prove_loop(id);
            continue;
        }
        if (!parameters.contains(id)) { prove(prove,id); continue; }
        auto [owner,arg] = parameters.at(id);
        require_binding(!calls[owner].empty(), "missing sample selector call");
        for (auto call : calls[owner]) {
            require_binding(4+arg < call.size(), "missing sample argument");
            prove(prove,call[4+arg]);
        }
    }
}

inline unsigned sample_limit(std::span<const uint32_t> words, uint8_t mask) {
    require_binding(!words.empty() && mask, "missing sample selector words");
    unsigned limit = 1;
    for (auto value : words) {
        const unsigned exponent = (value >> 23) & 255;
        require_binding(!value || (exponent && exponent < 255), "noncanonical selector float");
        for (unsigned n = 0; n < 8; ++n)
            if (mask & (1u << n)) limit = std::max(limit, ((value >> (4*n)) & 15u)+1);
    }
    return limit;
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
    require_binding(res.sampled_images.empty() && res.storage_images.size() <= 1 &&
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
        // Logical physical_reads.py ABI. Only trusted validated modules.
        const auto& name = compiler.get_name(r.id);
        const bool fault = !push && name == "fault_buffer";
        const bool pages = !push && name == "bda_pagetable";
        const bool heap = !push && name == "bda_heap";
        const bool flat = !push && name == "flattened_srt" && !compiler.buffer_requires_array_length(r.id);
        if (fault || pages || heap || flat) {
            const auto binding = fault ? 60u : pages ? 59u : heap ? 63u : p.vertex ? 61u : 126u;
            require_binding((p.vertex || flat) && runtime && compiler.get_type(r.type_id).array.empty() &&
                            compiler.get_decoration(r.id,spv::DecorationDescriptorSet) == (p.vertex ? 0u : 1u) &&
                            compiler.get_decoration(r.id,spv::DecorationBinding) == binding &&
                            compiler.has_decoration(r.id,spv::DecorationNonWritable) == !fault,
                            "unexpected physical read ABI");
        }
        require_binding(fault || flat || data || !runtime || (!push && p.size_table >= 0 && compiler.buffer_requires_array_length(r.id)),
                        "runtime buffer lacks array length");
        const size_t minimum = fault ? 36 : pages ? 16 : heap ? 8 : (data || flat) ? data_bytes(module,r.id) :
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
            if (fault || pages || heap) {
                auto& dest = fault ? p.fault : pages ? p.pages : p.heap;
                require_binding(dest < 0, "duplicate physical buffer");
                dest = int(slot);
            }
            p.bytes[slot] = minimum;
            p.runtime[slot] = runtime && !data;
        });
    };
    for (const auto& r : res.push_constant_buffers) buffer(r,true);
    for (const auto& r : res.storage_buffers) buffer(r,false);
    for (const auto& r : res.uniform_buffers) buffer(r,false);
    require_binding((p.pages >= 0) == (p.heap >= 0) && (p.fault >= 0) == (p.heap >= 0),
                    "incomplete physical read ABI");
    std::unordered_map<unsigned,unsigned> image_slots;
    // One private-to-the-draw, write-only logical output. Never import a
    // guest pointer or alias the input texture slots for the diagnostic.
    for (const auto& r : res.storage_images) {
        const auto& image = compiler.get_type(r.type_id).image;
        require_binding(!p.vertex && res.stage_outputs.empty() && res.separate_images.empty() &&
                        image.dim == spv::Dim2D && !image.arrayed && !image.ms && !image.depth &&
                        (image.format == spv::ImageFormatUnknown || image.format == spv::ImageFormatRgba32f) &&
                        compiler.get_type(image.type).basetype == SPIRType::Float && module.size() >= 5,
                        "unsupported storage output");
        bool write = false;
        for (size_t i = 5; i < module.size();) {
            const auto n = module[i] >> 16;
            require_binding(n && n <= module.size()-i, "invalid image instruction");
            const auto op = spv::Op(module[i]&65535);
            require_binding(op != spv::OpImageRead && op != spv::OpImageSparseRead &&
                            op != spv::OpImageTexelPointer, "storage output must be write only");
            write |= op == spv::OpImageWrite;
            i += n;
        }
        require_binding(write, "missing image store");
        slots(r,p.textures.size(),[&](unsigned i) {
            require_binding(p.image_output < 0, "multiple storage outputs");
            p.image_output = int(i);
        });
    }
    for (const auto& r : res.separate_images) {
        const auto& image = compiler.get_type(r.type_id).image;
        // Descriptor array length and per-descriptor image layers are
        // independent. All expanded slots have the same reflected shape.
        require_binding((!image.depth || (!image.ms && image.dim==spv::Dim2D)) &&
                        (!image.ms || (image.dim == spv::Dim2D && !image.arrayed)) &&
                        (image.dim == spv::Dim2D || (image.dim == spv::Dim3D && !image.arrayed)) &&
                        compiler.get_type(image.type).basetype == SPIRType::Float,
                        "unsupported sampled image shape");
        if (image.ms) p.minimum_samples = 2;
        const auto type = image.ms ? MTLTextureType2DMultisample :
                          image.dim == spv::Dim3D ? MTLTextureType3D :
                          image.arrayed ? MTLTextureType2DArray : MTLTextureType2D;
        slots(r, p.textures.size(), [&](unsigned i) {
            require_binding(!p.textures[i], "texture collision");
            image_slots.emplace(r.id,i);
            p.textures[i] = true;
            p.texture_types[i] = type;
            p.depth_inputs[i] = image.depth;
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
    if (p.dynamic_samples) {
        // Keep the caller-verified API available for other selector schemes.
        try { trace_selectors(p,module,image_slots); }
        catch (const std::runtime_error&) { p.selectors.fill(0); p.sample_count_word = -1; }
    }
    return p;
}

inline std::string describe(const Plan& p) {
    std::string text = p.kernel ? "vertex-kernel" : p.vertex ? "vertex" : "fragment";
    for (int i = 0; i < int(p.bytes.size()); ++i) {
        if (!p.bytes[i]) continue;
        text += (i == p.push ? " push" : i == p.data ? " data" : i == p.heap ? " heap" :
                 i == p.pages ? " pages" : i == p.fault ? " fault" : " buffer") + std::to_string(i) + ">=" +
                std::to_string(p.bytes[i]) + (p.runtime[i] ? "+4n" : "");
    }
    if (p.image_output >= 0) text += " image-output" + std::to_string(p.image_output);
    if (p.sample_count_word >= 0) text += " count_word=" + std::to_string(p.sample_count_word);
    if (p.size_table >= 0) text += " lengths" + std::to_string(p.size_table);
    for (unsigned i = 0; i < p.textures.size(); ++i)
        if (p.textures[i]) {
            text += " texture" + std::to_string(i);
            if (p.selectors[i]) text += "[map=" + std::to_string(p.selectors[i]) + "]";
            if (p.depth_inputs[i]) text += "[depth32]";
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
// Called only before submission or after completion. Never consume output
// from a draw with unresolved physical reads.
inline void check_faults(const Plan& p, const Bindings& b) {
    if (p.fault < 0) return;
    auto f = b.buffers[p.fault];
    require_binding(f && f.length == 36 && f.contents &&
                    !static_cast<const uint32_t*>(f.contents)[7], "physical read fault");
}

inline void validate_pages(std::span<const uint32_t> table, size_t heap_bytes) {
    require_binding(table.size() >= 4 && table[0] == 1 && table[2] == 32 && !table[3] &&
                    (table.size()-4)%8 == 0 && table[1] == (table.size()-4)/8,
                    "invalid physical table header");
    uint64_t end = 0;
    for (size_t i = 4; i < table.size(); i += 8) {
        auto field = [&](size_t j) { return table[i+j] | (uint64_t(table[i+j+1]) << 32); };
        auto start = field(0), limit = field(2), offset = field(4);
        require_binding(start >= end && limit > start && offset >= 4 &&
                        offset <= heap_bytes && limit-start <= heap_bytes-offset &&
                        table[i+6] == 1 && !table[i+7], "invalid physical read range");
        end = limit;
    }
}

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
    if (p.heap >= 0) {
        require_binding(p.fault >= 0 && p.pages >= 0, "missing physical read buffers");
        for (unsigned i = 0; i < p.bytes.size(); ++i)
            if (p.bytes[i] && int(i) != p.fault)
                require_binding(b.buffers[i] != b.buffers[p.fault], "aliased fault buffer");
        check_faults(p,b);
        validate_pages({static_cast<const uint32_t*>(b.buffers[p.pages].contents),
                        size_t(lengths[p.pages]/4)}, lengths[p.heap]);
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
                        (p.depth_inputs[i] ? t.pixelFormat == MTLPixelFormatDepth32Float :
                         t.pixelFormat == MTLPixelFormatRGBA8Unorm || t.pixelFormat == MTLPixelFormatBGRA8Unorm ||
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
