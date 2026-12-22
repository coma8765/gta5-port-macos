#pragma once

#include "spirv.hpp"
#include <cstdint>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bridge {
// The RDNA translator preserves inactive registers as
//     r = select(!helper, new_value, old_value).
// In loops this can retain old_value across every iteration. Prove which
// results are unobservable when the mask is false by tracing backwards
// from every non-arithmetic use, including control, memory and subgroup
// operations. On that path a select reads only its false arm. Following
// all Phi inputs to a fixed point includes backedges. At a live invocation
// the substitution is an identity. Never infer uniformity across lanes.
inline std::size_t simplify_loop_masks(std::vector<uint32_t>& words) {
    using namespace spv;
    using Id = uint32_t;
    using Inst = std::span<const Id>;
    if (words.size()<5 || words[0]!=0x07230203) return 0;
    auto walk = [&](auto visit) {
        for (std::size_t i=5; i<words.size();) {
            const std::size_t n=words[i]>>16;
            if (!n || n>words.size()-i) return false;
            visit(static_cast<Op>(words[i]&65535), Inst(words).subspan(i,n));
            i+=n;
        }
        return true;
    };
    Id helper{}, u{}, b{}, f{};
    bool loop{}, fragment{}, demote{};
    std::unordered_set<Id> zero, one, loads, flags, masks;
    // Trusted validator output. A helper predicate is stable even when
    // evaluated inside a loop, provided no invocation can be demoted.
    if (!walk([&](Op op, Inst a) {
        if (op==OpEntryPoint && a.size()>2 && a[1]==ExecutionModelFragment) fragment=true;
        if (op==OpLoopMerge) loop=true;
        if (op==OpDemoteToHelperInvocation) demote=true;
        if (op==OpDecorate && a.size()==4 && a[2]==DecorationBuiltIn && a[3]==BuiltInHelperInvocation) helper=a[1];
        if (op==OpTypeInt && a.size()==4 && a[2]==32 && !a[3]) u=a[1];
        if (op==OpTypeBool && a.size()==2) b=a[1];
        if (op==OpTypeFloat && a.size()==3 && a[2]==32) f=a[1];
        if (op==OpConstant && a.size()==4 && a[1]==u) {
            if (!a[3]) zero.insert(a[2]);
            if (a[3]==1) one.insert(a[2]);
        }
        if (op==OpLoad && a.size()==4 && a[1]==b && a[3]==helper) loads.insert(a[2]);
        if (op==OpSelect && a.size()==6 && a[1]==u && loads.contains(a[3]) &&
            one.contains(a[4]) && zero.contains(a[5])) flags.insert(a[2]);
        if (op==OpIEqual && a.size()==5 && a[1]==b && flags.contains(a[3]) && zero.contains(a[4]))
            masks.insert(a[2]);
        if (op==OpLogicalNot && a.size()==4 && a[1]==b && loads.contains(a[3])) masks.insert(a[2]);
    }) || !loop || !fragment || !helper || !u || !b || demote || masks.empty()) return 0;

    std::unordered_map<Id,Inst> inputs;
    std::unordered_set<Id> candidates, needed;
    std::vector<Id> pending;
    auto mark = [&](Inst values) {
        for (Id v:values)
            if (v<words[3] && needed.insert(v).second) pending.push_back(v);
    };
    walk([&](Op op, Inst a) {
        switch (op) {
        case OpSelect:
            if (a.size()==6 && a[1]==u && masks.contains(a[3])) {
                candidates.insert(a[2]);
                inputs[a[2]]=a.subspan(5);
                return;
            }
            [[fallthrough]];
        case OpPhi: case OpBitcast: case OpBitwiseAnd: case OpBitwiseOr:
        case OpBitwiseXor: case OpIAdd: case OpISub: case OpIMul:
        case OpFAdd: case OpFSub: case OpFMul: case OpFNegate:
        case OpLogicalNot: case OpLogicalAnd: case OpLogicalOr:
        case OpIEqual: case OpINotEqual: case OpULessThan: case OpUGreaterThan:
        case OpFOrdGreaterThan: case OpFUnordNotEqual:
            if (a.size()>=4 && (a[1]==u || a[1]==b || a[1]==f)) {
                inputs[a[2]]=a.subspan(3);
                return;
            }
            break;
        default: break;
        }
        // Literal operands may conservatively pin a result. Never guess
        // which arguments of an unfamiliar instruction are ID references.
        mark(a.subspan(1));
    });
    while (!pending.empty()) {
        const Id v=pending.back();
        pending.pop_back();
        auto it=inputs.find(v);
        if (it!=inputs.end()) mark(it->second);
    }
    std::size_t count{};
    std::vector<Id> result(words.begin(),words.begin()+5);
    result.reserve(words.size());
    walk([&](Op op, Inst a) {
        if (op==OpSelect && a.size()==6 && candidates.contains(a[2]) && !needed.contains(a[2])) {
            result.insert(result.end(),{(4u<<16)|OpCopyObject,u,a[2],a[4]});
            ++count;
        } else result.insert(result.end(),a.begin(),a.end());
    });
    if (count) words.swap(result);
    return count;
}
}
