#pragma once
#include "spirv.hpp"
#include "GLSL.std.450.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <unordered_map>
#include <unordered_set>

namespace bridge {
// For validated logical fragment modules and immutable, range-checked draw
// bindings only. The vote must reduce to any(P) for a draw-uniform P. A
// participating non-helper then observes P on either 32 or 64 lanes.
// No subgroup result other than that boolean may escape the reduction.
inline bool uniform_vote_safe(std::span<const uint32_t> words) {
    using namespace spv;
    using Id = uint32_t;
    if (words.size() < 5 || words[0] != 0x07230203) return false;
    std::unordered_set<Id> uniform, data, storage, local, pointers, blocks, uints;
    std::unordered_map<Id,Id> literal, lengths, predecessors;
    struct Check { Id index, object; };
    std::unordered_map<Id,Check> bounds, guarded;
    auto constant = [&](Id id, Id n) { return literal.contains(id) && literal.at(id) == n; };
    Id entry{}, current{}, voted{}, block{}, glsl{};
    bool logical = false, called = false;
    std::unordered_set<Id> from_buffer;
    std::array<Id,4> masks{};
    unsigned step = 0;
    for (size_t pos = 5; pos < words.size();) {
        const auto n = words[pos] >> 16;
        if (!n || n > words.size()-pos) return false;
        const auto op = Op(words[pos]&65535);
        const auto a = words.subspan(pos+1,n-1);
        pos += n;
        if (step == 1 || step == 2) {
            if (op != OpCompositeExtract || a.size()!=4 || a[2]!=masks[0] || a[3]!=step-1)
                return false;
            masks[step++] = a[1];
            continue;
        }
        if (step == 3) {
            if (op != OpBitwiseOr || a.size()!=4 || a[2]!=masks[1] || a[3]!=masks[2])
                return false;
            masks[step++] = a[1];
            continue;
        }
        if (step == 4) {
            if (op != OpINotEqual || a.size()!=4 || a[2]!=masks[3] || !constant(a[3],0))
                return false;
            ++step;
            continue;
        }
        if (step)
            for (Id operand : a)
                for (Id id : masks) if (operand == id) return false;

        // A sibling caller cannot introduce divergence before the vote.
        if (step && current != voted && (op==OpBranch || op==OpBranchConditional || op==OpKill))
            return false;
        switch (op) {
        case OpMemoryModel:
            if (a.size()!=2 || a[0]!=AddressingModelLogical) return false;
            logical = true;
            break;
        case OpEntryPoint:
            if (entry || a.size()<3 || a[0]!=ExecutionModelFragment) return false;
            entry = a[1];
            break;
        case OpExtInstImport:
            if (a.size()!=5 || std::memcmp(a.data()+1,"GLSL.std.450",13)) return false;
            glsl = a[0];
            break;
        case OpExtInst:
            if (a.size()<4 || a[2]!=glsl || (a[3]!=GLSLstd450UMin &&
                a[3]!=GLSLstd450FindUMsb && a[3]!=GLSLstd450UnpackHalf2x16)) return false;
            break;
        case OpDecorate:
            if (a.size()<2 || (a[1]==DecorationBuiltIn &&
                (a.size()!=3 || a[2]!=BuiltInHelperInvocation))) return false;
            if (a[1]==DecorationBinding && a.size()==3 && a[2]==127) data.insert(a[0]);
            break;
        case OpMemberDecorate:
            if (a.size()<3 || a[2]!=DecorationOffset) return false;
            break;
        case OpFunction:
            if (a.size()!=4 || (current && (!step || a[1]!=entry))) return false;
            current = a[1];
            break;
        case OpFunctionCall:
            // Only an unconditional, argument-free entry wrapper is supported.
            if (called || a.size()!=3 || current!=entry || a[2]!=voted || block==0) return false;
            called = true;
            break;
        case OpLabel:
            if (a.size()!=1) return false;
            block = a[0];
            blocks.insert(block);
            break;
        case OpBranch: case OpBranchConditional: {
            const bool conditional = op==OpBranchConditional;
            if (a.size()!=(conditional ? 3u : 1u)) return false;
            if (!step && conditional && !uniform.contains(a[0])) return false;
            for (unsigned i=conditional; i<a.size(); ++i)
                if (blocks.contains(a[i]) || (++predecessors[a[i]]>1 && guarded.contains(a[i])))
                    return false;
            if (conditional && bounds.contains(a[0]) && predecessors[a[1]]==1)
                guarded.emplace(a[1],bounds.at(a[0]));
            break;
        }
        case OpTypeInt:
            if (a.size()==3 && a[1]==32 && !a[2]) uints.insert(a[0]);
            break;
        case OpConstant:
            if (a.size()==3 && uints.contains(a[0])) {
                literal.emplace(a[1],a[2]);
                uniform.insert(a[1]);
            }
            break;
        case OpConstantTrue: case OpConstantFalse:
            if (a.size()!=2) return false;
            uniform.insert(a[1]);
            break;
        case OpVariable:
            if (a.size()<3) return false;
            if (a[2]==StorageClassStorageBuffer) storage.insert(a[1]);
            if (a[2]==StorageClassPrivate || a[2]==StorageClassFunction || a[2]==StorageClassOutput)
                local.insert(a[1]);
            break;
        case OpStore:
            if (a.size()!=2 || !local.contains(a[0])) return false;
            break;
        case OpAccessChain:
            if (a.size()==4 && storage.contains(a[2]) && constant(a[3],0))
                storage.insert(a[1]);
            if (a.size()==5 && storage.contains(a[2]) && constant(a[3],0)) {
                const auto it = guarded.find(block);
                if ((data.contains(a[2]) && literal.contains(a[4])) ||
                    (it!=guarded.end() && it->second.object==a[2] && it->second.index==a[4]))
                    pointers.insert(a[1]);
            }
            break;
        case OpArrayLength:
            if (a.size()==4 && storage.contains(a[2]) && !a[3]) {
                lengths.emplace(a[1],a[2]);
                uniform.insert(a[1]);
            }
            break;
        case OpLoad:
            if (a.size()==3 && uints.contains(a[0]) && pointers.contains(a[2])) {
                uniform.insert(a[1]);
                from_buffer.insert(a[1]);
            }
            break;
        case OpULessThan: case OpIEqual: case OpINotEqual: case OpBitwiseAnd:
        case OpShiftRightLogical:
            if (a.size()!=4) return false;
            if (uniform.contains(a[2]) && uniform.contains(a[3])) {
                if (op==OpShiftRightLogical && (!literal.contains(a[3]) || literal.at(a[3])>=32))
                    return false;
                if (op==OpULessThan && lengths.contains(a[3]))
                    bounds.emplace(a[1],Check{a[2],lengths.at(a[3])});
                uniform.insert(a[1]);
                if (from_buffer.contains(a[2]) || from_buffer.contains(a[3])) from_buffer.insert(a[1]);
            }
            break;
        case OpLogicalNot: case OpCopyObject:
            if (a.size()==3 && uniform.contains(a[2])) {
                uniform.insert(a[1]);
                if (from_buffer.contains(a[2])) from_buffer.insert(a[1]);
            }
            break;
        case OpSelect:
            if (a.size()==5 && uniform.contains(a[2]) && uniform.contains(a[3]) &&
                uniform.contains(a[4])) {
                uniform.insert(a[1]);
                if (from_buffer.contains(a[2]) || from_buffer.contains(a[3]) || from_buffer.contains(a[4]))
                    from_buffer.insert(a[1]);
            }
            break;
        case OpPhi:
            if (!step && a.size()==6 && uniform.contains(a[2]) && uniform.contains(a[4])) {
                uniform.insert(a[1]);
                if (from_buffer.contains(a[2]) || from_buffer.contains(a[4])) from_buffer.insert(a[1]);
            }
            break;
        case OpGroupNonUniformBallot:
            if (step || !current || a.size()!=4 || !from_buffer.contains(a[3]) ||
                !constant(a[2],ScopeSubgroup) || !uniform.contains(a[3])) return false;
            masks[0]=a[1];
            voted=current;
            ++step;
            break;
        case OpKill: case OpReturn:
            if (!step) return false;
            break;
        case OpName: case OpCapability: case OpExtension: case OpExecutionMode:
        case OpTypeVoid: case OpTypeBool: case OpTypeFloat: case OpTypeVector:
        case OpTypeImage: case OpTypeSampler: case OpTypeSampledImage: case OpTypeArray:
        case OpTypeRuntimeArray: case OpTypeStruct: case OpTypePointer: case OpTypeFunction:
        case OpConstantComposite: case OpConstantNull: case OpSelectionMerge: case OpFunctionEnd:
        case OpCompositeExtract: case OpCompositeConstruct: case OpBitcast: case OpLogicalAnd:
        case OpLogicalOr: case OpSampledImage: case OpImageSampleImplicitLod:
        case OpImageSampleExplicitLod: case OpAll: case OpConvertFToU: case OpBitFieldUExtract:
        case OpBitwiseOr: case OpFSub: case OpFMul: case OpFOrdGreaterThan:
        case OpFOrdLessThanEqual: case OpUGreaterThan: case OpULessThanEqual:
        case OpShiftLeftLogical: case OpISub: case OpVectorExtractDynamic:
            break;
        default: return false;
        }
    }
    return logical && entry && step==5 && (voted==entry || called);
}
}
