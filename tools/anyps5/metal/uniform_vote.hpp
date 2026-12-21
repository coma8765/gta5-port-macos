#pragma once
#include "spirv.hpp"
#include "GLSL.std.450.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bridge {
// A ballot may skip the rest of a fragment when no lane survives. A
// non-helper with P=true always takes the live arm, independent of group
// size. For P=false the exact two epilogues below discard the fragment
// in either arm. Helpers have no externally visible stores. The caller
// also checks forward-only branches, local stores and no further subgroup
// operations. Never allow implicit derivatives in the skipped region.
inline bool masked_vote_exit(std::span<const uint32_t> suffix, uint32_t predicate,
                             uint32_t any, uint32_t helper,
                             const std::unordered_set<uint32_t>& function_vars,
                             const std::unordered_map<uint32_t,uint32_t>& literal) {
    using namespace spv;
    std::vector<std::span<const uint32_t>> code;
    while (!suffix.empty()) {
        const auto n = suffix.front() >> 16;
        if (!n || n > suffix.size()) return false;
        if ((suffix.front() & 65535) == OpFunctionEnd) break;
        code.push_back(suffix.first(n));
        suffix = suffix.subspan(n);
    }
    if (!helper || suffix.empty() || code.size()<31) return false;
    auto match = [&](size_t i, Op op, unsigned n) {
        return code[i].size()==n+1 && (code[i][0]&65535)==op;
    };
    auto value = [&](uint32_t id, uint32_t n) {
        return literal.contains(id) && literal.at(id)==n;
    };
    const auto dead = code.size()-13;
    const auto exit = dead-11;
    if (!match(0,OpLogicalNot,3) || code[0][3]!=any || !match(1,OpSelectionMerge,2) ||
        !match(2,OpBranchConditional,3) || code[2][1]!=code[0][2] ||
        !match(3,OpLabel,1) || code[2][3]!=code[3][1] || code[1][1]!=code[3][1] ||
        !match(dead,OpLabel,1) || code[2][2]!=code[dead][1] ||
        !match(4,OpCompositeConstruct,6) || !match(5,OpSelect,5) ||
        code[5][3]!=predicate || !value(code[5][4],1) || !value(code[5][5],0) ||
        !match(6,OpStore,2) || code[6][2]!=code[5][2]) return false;
    const auto mask = code[6][1];
    if (!function_vars.contains(mask) || !match(dead+1,OpStore,2) ||
        code[dead+1][1]!=mask || !value(code[dead+1][2],0)) return false;

    // if (!(mask != 0 || HelperInvocation)) kill; return;
    auto epilogue = [&](size_t i) {
        const auto* e = code.data()+i;
        return match(i,OpLoad,3) && e[0][3]==mask &&
            match(i+1,OpINotEqual,4) && e[1][3]==e[0][2] && value(e[1][4],0) &&
            match(i+2,OpLoad,3) && e[2][3]==helper &&
            match(i+3,OpLogicalOr,4) && e[3][3]==e[1][2] && e[3][4]==e[2][2] &&
            match(i+4,OpLogicalNot,3) && e[4][3]==e[3][2] &&
            match(i+5,OpSelectionMerge,2) && match(i+6,OpBranchConditional,3) &&
            e[6][1]==e[4][2] && match(i+7,OpLabel,1) && e[6][2]==e[7][1] &&
            match(i+8,OpKill,0) && match(i+9,OpLabel,1) && e[6][3]==e[9][1] &&
            e[5][1]==e[9][1] && match(i+10,OpReturn,0);
    };
    if (!epilogue(exit) || !epilogue(dead+2)) return false;
    std::unordered_set<uint32_t> targets;
    for (size_t i=7; i<exit; ++i)
        if (match(i,OpLabel,1)) targets.insert(code[i][1]);
    for (size_t i=7; i<exit; ++i) {
        auto a = code[i];
        for (auto id : a.subspan(1)) if (id==any || id==code[0][2]) return false;
        switch (Op(a[0]&65535)) {
        case OpStore:
            if (a.size()!=3 || a[1]==mask) return false;
            break;
        case OpBranch:
            if (a.size()!=2 || !targets.contains(a[1])) return false;
            break;
        case OpBranchConditional:
            if (a.size()!=4 || !targets.contains(a[2]) || !targets.contains(a[3])) return false;
            break;
        case OpReturn: case OpKill: return false;
        default: break; // checked by the shared opcode allowlist
        }
    }
    return true;
}

// For validated logical fragment modules and immutable, range-checked draw
// bindings only. Allow a masked exit or any(P) for a draw-uniform P. A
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
    bool logical = false, called = false, uniform_path = true;
    Id helper{}, masked{};
    std::unordered_set<Id> function_vars;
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
            if (masked && !masked_vote_exit(words.subspan(pos), masked, a[1], helper,
                                             function_vars, literal)) return false;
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
                a[3]!=GLSLstd450RoundEven && a[3]!=GLSLstd450FindUMsb &&
                a[3]!=GLSLstd450UnpackHalf2x16)) return false;
            break;
        case OpDecorate:
            if (a.size()<2 || (a[1]==DecorationBuiltIn &&
                (a.size()!=3 || a[2]!=BuiltInHelperInvocation))) return false;
            if (a[1]==DecorationBuiltIn) helper=a[0];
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
            if (!step && conditional && !uniform.contains(a[0])) uniform_path=false;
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
            if (a[2]==StorageClassFunction) function_vars.insert(a[1]);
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
            if (step || !current || a.size()!=4 || !constant(a[2],ScopeSubgroup)) return false;
            if (!uniform_path || !from_buffer.contains(a[3]) || !uniform.contains(a[3])) {
                for (const auto& [target,count] : predecessors)
                    if (!blocks.contains(target)) return false;
                masked=a[3];
            }
            masks[0]=a[1];
            voted=current;
            ++step;
            break;
        case OpImageSampleImplicitLod: case OpImageSampleExplicitLod:
            if (masked) return false; // includes any caller after the masked exit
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
        case OpLogicalOr: case OpSampledImage: case OpAll: case OpConvertFToU: case OpBitFieldUExtract:
        case OpBitwiseXor: case OpFAdd: case OpIAdd: case OpFOrdGreaterThanEqual:
        case OpFOrdLessThan: case OpFUnordNotEqual:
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
