#pragma once

#include "spirv.hpp"
#include "GLSL.std.450.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bridge {
// For the paired compiler's SIMD32 target, testing one's own bit in
// ballot(P).x equals P. The translator also uses any(P) to skip a masked
// register update. That branch may become per-invocation only if the body
// is pure, terminates, and every escaping value agrees on inactive lanes.
// Trusted validated SPIR-V only. Never approximate a subgroup builtin.
inline bool simplify_vertex_vote(std::vector<uint32_t>& words) {
    using namespace spv;
    using Id = uint32_t;
    using Inst = std::span<const Id>;
    if (words.size()<5 || words[0]!=0x07230203) return false;
    std::vector<Inst> code;
    std::unordered_map<Id,Id> literal;
    std::unordered_map<Id,size_t> functions, labels;
    Id lane{}, u{}, b{}, truth{}, entry{}, glsl{};
    for (size_t i=5; i<words.size();) {
        const size_t n=words[i]>>16;
        if (!n || n>words.size()-i) return false;
        auto a=Inst(words).subspan(i,n);
        const auto op=Op(a[0]&65535);
        if (op==OpEntryPoint) {
            if (entry || n<4 || a[1]!=ExecutionModelVertex) return false;
            entry=a[2];
        }
        if (op==OpTypeInt && n==4 && a[2]==32 && !a[3]) u=a[1];
        if (op==OpTypeBool && n==2) b=a[1];
        if (op==OpConstant && n==4 && a[1]==u) literal[a[2]]=a[3];
        if (op==OpConstantTrue && n==3 && a[1]==b) truth=a[2];
        if (op==OpExtInstImport && n==6 && !std::memcmp(a.data()+2,"GLSL.std.450",13)) glsl=a[1];
        if (op==OpFunction && n==5) functions.emplace(a[2],code.size());
        if (op==OpLabel && n==2) labels.emplace(a[1],code.size());
        if (op==OpDecorate && n==4 && a[2]==DecorationBuiltIn && a[3]==BuiltInSubgroupLocalInvocationId) {
            if (lane) return false;
            lane=a[1];
        }
        if ((op==OpDecorate && n>=3 && a[2]==DecorationVolatile) ||
            (op==OpMemberDecorate && n>=4 && a[3]==DecorationVolatile)) return false;
        code.push_back(a);
        i+=n;
    }
    if (!entry || !u || !b || !truth || !lane || !functions.contains(entry)) return false;
    auto is=[](Inst a, Op op, size_t n){return a.size()==n && (a[0]&65535)==op;};
    auto constant=[&](Id x,Id value){return literal.contains(x) && literal.at(x)==value;};
    auto extract=[&](Inst a,Id src,Id index) {
        return is(a,OpCompositeExtract,5) && a[1]==u && a[3]==src && a[4]==index;
    };
    // In SIMD32 lane < 32 always holds. Some modules retain .y and
    // an upper-word expression on the unused arm of the lane select.
    std::unordered_set<Id> high, zero_phi;
    auto self=[&](const Inst* q) {
        return is(q[0],OpLoad,4) && q[0][1]==u && q[0][3]==lane &&
            is(q[1],OpULessThan,5) && q[1][3]==q[0][2] && constant(q[1][4],32) &&
            is(q[2],OpSelect,6) && q[2][3]==q[1][2] && (constant(q[2][5],0) || high.contains(q[2][5])) &&
            is(q[3],OpBitwiseAnd,5) && q[3][3]==q[0][2] && constant(q[3][4],31) &&
            is(q[4],OpShiftRightLogical,5) && q[4][3]==q[2][2] && q[4][4]==q[3][2] &&
            is(q[5],OpBitwiseAnd,5) && q[5][3]==q[4][2] && constant(q[5][4],1) &&
            is(q[6],OpINotEqual,5) && q[6][3]==q[5][2] && constant(q[6][4],0);
    };
    auto pure=[&](Inst a) {
        switch (Op(a[0]&65535)) {
        case OpLoad: return a.size()==4;
        case OpSampledImage: return a.size()==5;
        case OpImageFetch: case OpImageSampleExplicitLod: return a.size()==7 && a[5]==ImageOperandsLodMask;
        case OpExtInst:
            return glsl && a.size()>=6 && a[3]==glsl &&
                (a[4]==GLSLstd450RoundEven || a[4]==GLSLstd450FAbs || a[4]==GLSLstd450Floor ||
                 a[4]==GLSLstd450Exp2 || a[4]==GLSLstd450Log2 || a[4]==GLSLstd450Fma ||
                 a[4]==GLSLstd450Trunc || a[4]==GLSLstd450Sin || a[4]==GLSLstd450Cos ||
                 a[4]==GLSLstd450Fract || a[4]==GLSLstd450Sqrt ||
                 a[4]==GLSLstd450InverseSqrt || a[4]==GLSLstd450UMin || a[4]==GLSLstd450FindUMsb);
        case OpLabel: case OpPhi: case OpSelect: case OpSelectionMerge: case OpAccessChain: case OpArrayLength:
        case OpCompositeExtract: case OpCompositeConstruct: case OpBitcast: case OpCopyObject:
        case OpBitwiseAnd: case OpBitwiseOr: case OpBitwiseXor: case OpBitFieldUExtract:
        case OpShiftLeftLogical: case OpShiftRightLogical: case OpLogicalAnd: case OpLogicalOr:
        case OpIEqual: case OpINotEqual: case OpULessThan: case OpUGreaterThan:
        case OpIAddCarry: case OpUMulExtended: case OpUGreaterThanEqual: case OpShiftRightArithmetic:
        case OpIAdd: case OpISub: case OpIMul: case OpFAdd: case OpFMul: case OpFSub:
        case OpLogicalNot: case OpVectorExtractDynamic: case OpVectorInsertDynamic:
        case OpFOrdGreaterThan: case OpFOrdGreaterThanEqual: case OpFOrdLessThan: case OpFOrdLessThanEqual:
        case OpFNegate: case OpFOrdEqual: case OpFOrdNotEqual: case OpFUnordNotEqual: case OpConvertFToS:
        case OpULessThanEqual: case OpFDiv: case OpConvertFToU:
        case OpSLessThan: case OpSNegate: case OpConvertUToF: return true;
        default: return false;
        }
    };
    // The only permitted helper back edge is a four-component loop:
    // unsigned i = phi(0,i+1), continue while i < 4. Require the exact
    // increment in the continue block. No recursive or nested calls.
    std::unordered_set<Id> proven;
    auto helper=[&](Id id) {
        if (proven.contains(id)) return true;
        if (!functions.contains(id) || id==entry) return false;
        size_t header=0, back=0;
        bool returns_value=false;
        for (size_t i=functions.at(id)+1; i<code.size(); ++i) {
            auto a=code[i];
            if (is(a,OpFunctionEnd,1)) {
                // A declaration has no body from which to prove purity.
                if (!header || !returns_value) return false;
                proven.insert(id);
                return true;
            }
            if (is(a,OpLabel,2)) header=i;
            auto forward=[&](Id x){return labels.contains(x) && labels.at(x)>i;};
            if (is(a,OpSwitch,3)) { if (!forward(a[2])) return false; }
            else if (is(a,OpBranch,2)) { if (i!=back && !forward(a[1])) return false; }
            else if (is(a,OpBranchConditional,4)) {
                if (!forward(a[2]) || !forward(a[3])) return false;
            } else if (is(a,OpLoopMerge,4)) {
                if (back || !header || header+2>=i || !forward(a[2]) || i+1>=code.size()) return false;
                auto cmp=code[i-1], branch=code[i+1];
                const size_t cont=labels.at(a[2]);
                if (!is(cmp,OpULessThan,5) || !constant(cmp[4],4) ||
                    !is(branch,OpBranchConditional,4) || branch[1]!=cmp[2] || branch[3]!=a[1] ||
                    cont+2>=code.size() || !labels.contains(a[1]) || labels.at(a[1])<=cont+2) return false;
                auto add=code[cont+1], jump=code[cont+2];
                if (!is(add,OpIAdd,5) || add[1]!=u || add[3]!=cmp[3] || !constant(add[4],1) ||
                    !is(jump,OpBranch,2) || jump[1]!=code[header][1]) return false;
                for (size_t j=header+1; j<i-1; ++j) {
                    auto phi=code[j];
                    if (is(phi,OpPhi,7) && phi[1]==u && phi[2]==cmp[3] && constant(phi[3],0) &&
                        labels.contains(phi[4]) && labels.at(phi[4])<header &&
                        phi[5]==add[2] && phi[6]==a[2]) back=cont+2;
                }
                if (!back) return false;
            } else if (is(a,OpReturnValue,2)) returns_value=true;
            else if (!is(a,OpFunctionParameter,3) && !pure(a)) return false;
        }
        return false;
    };
    // A two-arm vote may have different live results. Only replace any(P)
    // there if every lane has the same P. Track scalar expressions rooted
    // in constants, push constants and immutable, uniformly addressed loads.
    // Require output-only stores in all functions for this extra proof.
    std::unordered_set<Id> uniform, outputs;
    std::unordered_map<Id,size_t> incoming;
    bool immutable=true, in_function=false;
    for (size_t i=0; i<code.size(); ++i) {
        auto a=code[i];
        auto op=Op(a[0]&65535);
        if (is(a,OpCapability,2) && a[1]==CapabilityLinkage) immutable=false;
        // Identical float comparisons must not have different precision
        // or NaN contracts on opposite edges.
        if (op==OpDecorate && a.size()>=3 &&
            (a[2]==DecorationRelaxedPrecision || a[2]==DecorationFPFastMathMode)) immutable=false;
        if (is(a,OpVariable,4) && a[3]==StorageClassOutput) outputs.insert(a[2]);
        if (op==OpAccessChain && a.size()>=5 && outputs.contains(a[3])) outputs.insert(a[2]);
        if (op==OpFunction) in_function=true;
        if (op==OpFunctionEnd) in_function=false;
        if (!in_function || pure(a)) continue;
        auto edge=[&](Id label){ if (!incoming.emplace(label,i).second) incoming[label]=0; };
        switch (op) {
        case OpStore: immutable &= a.size()==3 && outputs.contains(a[1]); break;
        case OpBranch: if (a.size()==2) edge(a[1]); else immutable=false; break;
        case OpBranchConditional:
            if (a.size()>=4) { edge(a[2]); edge(a[3]); }
            else immutable=false;
            break;
        case OpSwitch: if (a.size()==3) edge(a[2]); else immutable=false; break;
        case OpFunction: case OpFunctionCall: case OpFunctionParameter: case OpReturn: case OpReturnValue:
        case OpNot:
        case OpLoopMerge: case OpGroupNonUniformBallot: break;
        default: immutable=false; break;
        }
    }
    // For a bounds-checked read, both phi inputs must be uniform and
    // both unconditional chains must start at one uniform decision.
    auto decision=[&](Id label) -> size_t {
        for (unsigned depth=0; depth<8 && labels.contains(label) && incoming.contains(label); ++depth) {
            auto i=incoming.at(label);
            if (!i || i>=labels.at(label)) break;
            auto a=code[i];
            if (is(a,OpBranchConditional,4) && uniform.contains(a[1])) return i;
            if (!is(a,OpBranch,2)) break;
            while (i && !is(code[i],OpLabel,2)) --i;
            if (!i) break;
            label=code[i][1];
        }
        return 0;
    };
    // A divergent decision can duplicate the same uniform comparison
    // on both edges. Intern only deterministic, typed expressions over
    // proven uniform IDs. Loads and phi nodes keep their own identity.
    std::map<std::array<Id,5>,Id> expressions;
    std::unordered_map<Id,Id> equivalent;
    auto root=[&](Id id){return equivalent.contains(id)?equivalent.at(id):id;};
    auto remember=[&](Inst a) {
        switch (Op(a[0]&65535)) {
        case OpBitcast: case OpBitwiseAnd: case OpIEqual: case OpSelect:
        case OpLogicalAnd: case OpULessThanEqual: case OpFOrdLessThan: {
            std::array<Id,5> key{a[0],a[1]};
            for (size_t k=3;k<a.size();++k) key[k-1]=root(a[k]);
            equivalent.emplace(a[2],expressions.emplace(key,a[2]).first->second);
            break;
        }
        default: break;
        }
    };
    auto track_uniform=[&](Inst a) {
        switch (Op(a[0]&65535)) {
        case OpConstant: return a.size()==4;
        case OpVariable: return a.size()==4 &&
            (a[3]==StorageClassPushConstant || a[3]==StorageClassStorageBuffer);
        case OpAccessChain: return a.size()>=5 && std::all_of(a.begin()+3,a.end(),[&](Id x){return uniform.contains(x);});
        case OpLoad: case OpCopyObject: case OpBitcast: case OpLogicalNot:
            return a.size()==4 && uniform.contains(a[3]);
        case OpArrayLength: return a.size()==5 && uniform.contains(a[3]);
        case OpSelect: return a.size()==6 && uniform.contains(a[3]) && uniform.contains(a[4]) && uniform.contains(a[5]);
        case OpFOrdGreaterThanEqual: case OpLogicalAnd: case OpULessThanEqual: case OpIEqual:
        case OpBitwiseAnd: case OpShiftRightLogical: case OpIAdd: case OpULessThan: case OpFOrdLessThan:
            return a.size()==5 && uniform.contains(a[3]) && uniform.contains(a[4]);
        case OpPhi:
            if (a.size()==7 && uniform.contains(a[3]) && uniform.contains(a[5])) {
                if (root(a[3])==root(a[5])) return true;
                auto i=decision(a[4]);
                return i && i==decision(a[6]);
            }
            return false;
        default: return false;
        }
    };
    std::unordered_map<Id,Id> lane_masks;
    auto guard=[&](size_t start, Id predecessor) {
        if (!predecessor || start<2 || start+8>=code.size()) return false;
        const auto* p=code.data()+start;
        if (!is(p[-2],OpLogicalNot,4) || !is(p[-1],OpLogicalNot,4) ||
            p[-1][3]!=p[-2][2] || p[0][4]!=p[-1][2] ||
            !is(p[3],OpBitwiseOr,5) || p[3][3]!=p[1][2] || p[3][4]!=p[2][2] ||
            !is(p[4],OpINotEqual,5) || p[4][3]!=p[3][2] || !constant(p[4][4],0) ||
            !is(p[5],OpLogicalNot,4) || p[5][3]!=p[4][2] ||
            !is(p[6],OpSelectionMerge,3) || !is(p[7],OpBranchConditional,4) ||
            p[7][1]!=p[5][2] ||
            !is(p[8],OpLabel,2) || p[8][1]!=p[7][3]) return false;
        const Id active=p[-2][3], merge=p[6][1];
        if (!labels.contains(merge) || labels.at(merge)<=start+8) return false;
        if (immutable && uniform.contains(active)) return true;
        if (p[7][2]!=merge) return false;
        const size_t stop=labels.at(merge);
        // Every edge in the masked body must go forward to this merge.
        std::unordered_set<Id> targets{merge};
        for (size_t i=stop; i-->start+8;) {
            auto a=code[i];
            if (is(a,OpBranch,2)) { if (!targets.contains(a[1])) return false; }
            else if (is(a,OpBranchConditional,4)) {
                if (!targets.contains(a[2]) || !targets.contains(a[3])) return false;
            } else if (is(a,OpSwitch,3)) {
                if (!targets.contains(a[2])) return false;
            } else if (is(a,OpLabel,2)) targets.insert(a[1]);
            else if ((a[0]&65535)==OpFunctionCall) {
                if (a.size()<4 || !helper(a[3])) return false;
            } else if ((a[0]&65535)!=OpGroupNonUniformBallot && !pure(a)) return false;
        }
        std::unordered_map<Id,Id> inactive;
        auto fallback=[&](Id x){return inactive.contains(x)?inactive.at(x):x;};
        // Nested exec-mask updates can retest a subset of the original
        // mask. For this lane M=false implies (M & X)=false. Require the
        // full self-bit pattern; all nested ballots, mask expressions and
        // their uses must pass the same transactional rewrite below.
        std::unordered_set<Id> subsets, disabled{active};
        if (lane_masks.contains(active)) subsets.insert(lane_masks.at(active));
        for (size_t i=start+8; i<stop; ++i) {
            auto a=code[i];
            if (is(a,OpBitwiseAnd,5) && (subsets.contains(a[3]) || subsets.contains(a[4])))
                subsets.insert(a[2]);
            if (i+6<stop && self(code.data()+i) && subsets.contains(code[i+2][4]))
                disabled.insert(code[i+6][2]);
            if (is(a,OpLogicalAnd,5) && (disabled.contains(a[3]) || disabled.contains(a[4])))
                disabled.insert(a[2]);
            if (is(a,OpSelect,6) && disabled.contains(a[3])) inactive[a[2]]=fallback(a[5]);
            if ((a[0]&65535)==OpPhi && a.size()>=5) {
                const auto x=fallback(a[3]);
                bool same=true;
                for (size_t j=5; j<a.size(); j+=2) same &= fallback(a[j])==x;
                if (same) inactive[a[2]]=x;
            }
        }
        size_t after=stop+1;
        while (after<code.size() && (code[after][0]&65535)==OpPhi) {
            auto a=code[after++];
            if (a.size()!=7 || a[4]!=predecessor || !targets.contains(a[6]) ||
                a[6]==merge || fallback(a[5])!=a[3]) return false;
        }
        // Debug instructions may precede or separate merge Phis.
        if (after==code.size()) return false;
        auto next=Op(code[after][0]&65535);
        return next!=OpLine && next!=OpNoLine && (next!=OpExtInst || pure(code[after]));
    };

    // Keep the predicate for this invocation's bit of each mask. Intersection
    // is logical AND for that bit. Reject any observation of the other bits.
    std::unordered_map<Id,Id> masks;
    std::unordered_set<Id> hidden, ballots;
    std::vector<bool> rewritten(code.size());
    std::vector<Id> out(words.begin(),words.begin()+5);
    auto copy=[&](Id dst, Id src){out.insert(out.end(),{(4u<<16)|OpCopyObject,b,dst,src});};
    bool main=false, guarded=false, tested=false;
    Id predecessor{};
    for (size_t i=0; i<code.size(); ++i) {
        const auto* p=code.data()+i;
        auto a=*p;
        auto op=Op(a[0]&65535);
        if (is(a,OpFunction,5)) { main=a[2]==entry; predecessor=0; }
        if (op==OpFunctionEnd) main=false;
        if (is(a,OpLabel,2)) predecessor=a[1];
        if (main && op==OpLoopMerge) return false;
        if (immutable && track_uniform(a)) { uniform.insert(a[2]); remember(a); }
        size_t count=0;
        if (op==OpGroupNonUniformBallot) {
            if (!main || !is(a,op,5) || !constant(a[3],ScopeSubgroup) ||
                hidden.contains(a[4]) || i+2>=code.size() || !extract(p[1],a[2],0)) return false;
            if (extract(p[2],a[2],1) && i+3<code.size() && is(p[3],OpBitwiseOr,5)) {
                if (!guard(i,predecessor)) return false;
                guarded=true;
                copy(p[4][2],a[4]);
                for (size_t j=5; j<8; ++j) out.insert(out.end(),p[j].begin(),p[j].end());
                for (size_t j=0; j<6; ++j) hidden.insert(p[j][2]);
                count=8;
            } else {
                ballots.insert(a[2]);
                masks[p[1][2]]=a[4];
                hidden.insert(a[2]);
                hidden.insert(p[1][2]);
                count=2;
            }
        } else if (main && is(a,OpPhi,7) && a[1]==u && masks.contains(a[3]) && masks.contains(a[5])) {
            // Each incoming edge supplies its own predicate for the same lane.
            out.insert(out.end(),{(7u<<16)|OpPhi,b,a[2],masks.at(a[3]),a[4],masks.at(a[5]),a[6]});
            masks[a[2]]=a[2];
            hidden.insert(a[2]);
            count=1;
        } else if (main && is(a,OpPhi,7) && a[1]==u && constant(a[3],0) && constant(a[5],0)) {
            zero_phi.insert(a[2]);
        } else if (main && is(a,OpNot,4) && masks.contains(a[3])) {
            out.insert(out.end(),{(4u<<16)|OpLogicalNot,b,a[2],masks.at(a[3])});
            masks[a[2]]=a[2];
            hidden.insert(a[2]);
            count=1;
        } else if (main && ((is(a,OpCompositeExtract,5) && ballots.contains(a[3]) && a[4]==1) ||
                   (is(a,OpNot,4) && high.contains(a[3])) ||
                   (is(a,OpBitwiseAnd,5) && (high.contains(a[3]) || zero_phi.contains(a[3])) &&
                     high.contains(a[4])))) {
            // These discarded upper words must never escape to retained code.
            high.insert(a[2]);
            hidden.insert(a[2]);
            count=1;
        } else if (main && is(a,OpBitwiseAnd,5) && masks.contains(a[3]) && masks.contains(a[4])) {
            out.insert(out.end(),{(5u<<16)|OpLogicalAnd,b,a[2],masks.at(a[3]),masks.at(a[4])});
            masks[a[2]]=a[2];
            hidden.insert(a[2]);
            count=1;
        } else if (op==OpLoad && a.size()>=4 && a[3]==lane) {
            if (!main || i+6>=code.size() || !self(p) || !masks.contains(p[2][4])) return false;
            tested=true;
            lane_masks.emplace(p[6][2],p[2][4]);
            copy(p[6][2],masks.at(p[2][4]));
            if (uniform.contains(masks.at(p[2][4]))) uniform.insert(p[6][2]);
            for (size_t j=0; j<6; ++j) hidden.insert(p[j][2]);
            count=7;
        }
        if (count) {
            for (size_t j=0; j<count; ++j) rewritten[i+j]=true;
            i+=count-1;
        } else out.insert(out.end(),a.begin(),a.end());
    }
    if (!guarded || !tested) return false;
    // Literal collisions conservatively decline the optimization. Leave
    // the now-unused input declaration intact.
    for (size_t i=0; i<code.size(); ++i) if (!rewritten[i])
        for (auto id:code[i].subspan(1)) if (hidden.contains(id)) return false;
    words.swap(out);
    return true;
}
}
