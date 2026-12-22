#pragma once

#include "spirv.hpp"
#include <algorithm>
#include <cstdint>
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
    std::vector<size_t> votes;
    std::unordered_map<Id,Id> literal;
    Id lane{}, u{}, b{}, truth{};
    bool vertex{};
    for (size_t i=5; i<words.size();) {
        const size_t n=words[i]>>16;
        if (!n || n>words.size()-i) return false;
        auto a=Inst(words).subspan(i,n);
        const auto op=Op(a[0]&65535);
        if (op==OpEntryPoint) {
            if (vertex || n<4 || a[1]!=ExecutionModelVertex) return false;
            vertex=true;
        }
        if (op==OpTypeInt && n==4 && a[2]==32 && !a[3]) u=a[1];
        if (op==OpTypeBool && n==2) b=a[1];
        if (op==OpConstant && n==4 && a[1]==u) literal[a[2]]=a[3];
        if (op==OpConstantTrue && n==3 && a[1]==b) truth=a[2];
        if (op==OpDecorate && n==4 && a[2]==DecorationBuiltIn && a[3]==BuiltInSubgroupLocalInvocationId) {
            if (lane) return false;
            lane=a[1];
        }
        if ((op==OpDecorate && n>=3 && a[2]==DecorationVolatile) ||
            (op==OpMemberDecorate && n>=4 && a[3]==DecorationVolatile)) return false;
        if (op==OpGroupNonUniformBallot) votes.push_back(code.size());
        if (op==OpLoopMerge && votes.size()<3) return false;
        code.push_back(a);
        i+=n;
    }
    if (!vertex || !u || !b || !truth || !lane || votes.size()!=3) return false;
    const auto start=votes[0];
    if (start<2 || start+21>=code.size() || votes[1]!=start+2 || votes[2]!=start+13) return false;
    const auto* p=code.data()+start;
    auto is=[](Inst a, Op op, size_t n){return a.size()==n && (a[0]&65535)==op;};
    auto constant=[&](Id x,Id value){return literal.contains(x) && literal.at(x)==value;};
    auto ballot=[&](Inst a){return is(a,OpGroupNonUniformBallot,5) && constant(a[3],ScopeSubgroup);};
    auto extract=[&](Inst a,Id src,Id index) {
        return is(a,OpCompositeExtract,5) && a[1]==u && a[3]==src && a[4]==index;
    };
    auto self=[&](const Inst* q,Id mask) {
        return is(q[0],OpLoad,4) && q[0][1]==u && q[0][3]==lane &&
            is(q[1],OpULessThan,5) && q[1][3]==q[0][2] && constant(q[1][4],32) &&
            is(q[2],OpSelect,6) && q[2][3]==q[1][2] && q[2][4]==mask && constant(q[2][5],0) &&
            is(q[3],OpBitwiseAnd,5) && q[3][3]==q[0][2] && constant(q[3][4],31) &&
            is(q[4],OpShiftRightLogical,5) && q[4][3]==q[2][2] && q[4][4]==q[3][2] &&
            is(q[5],OpBitwiseAnd,5) && q[5][3]==q[4][2] && constant(q[5][4],1) &&
            is(q[6],OpINotEqual,5) && q[6][3]==q[5][2] && constant(q[6][4],0);
    };
    if (!is(p[-2],OpLabel,2) || !is(p[-1],OpULessThan,5) ||
        !ballot(p[0]) || p[0][4]!=p[-1][2] || !extract(p[1],p[0][2],0) ||
        !ballot(p[2]) || p[2][4]!=truth || !extract(p[3],p[2][2],0) || !self(p+4,p[1][2]) ||
        !is(p[11],OpLogicalNot,4) || p[11][3]!=p[10][2] ||
        !is(p[12],OpLogicalNot,4) || p[12][3]!=p[11][2] ||
        !ballot(p[13]) || p[13][4]!=p[12][2] ||
        !extract(p[14],p[13][2],0) || !extract(p[15],p[13][2],1) ||
        !is(p[16],OpBitwiseOr,5) || p[16][3]!=p[14][2] || p[16][4]!=p[15][2] ||
        !is(p[17],OpINotEqual,5) || p[17][3]!=p[16][2] || !constant(p[17][4],0) ||
        !is(p[18],OpLogicalNot,4) || p[18][3]!=p[17][2] ||
        !is(p[19],OpSelectionMerge,3) || !is(p[20],OpBranchConditional,4) ||
        p[20][1]!=p[18][2] || p[20][2]!=p[19][1] ||
        !is(p[21],OpLabel,2) || p[21][1]!=p[20][3]) return false;

    const Id active=p[10][2], merge=p[19][1];
    // Scan backwards from the merge to ensure every branch is forward
    // and reaches this merge, with no return, store, call or volatile load.
    size_t stop=start+21;
    while (stop<code.size() && !(is(code[stop],OpLabel,2) && code[stop][1]==merge)) ++stop;
    if (stop==code.size() || stop==start+21) return false;
    std::unordered_set<Id> targets{merge};
    std::unordered_map<Id,Id> inactive;
    for (size_t i=stop; i-->start+21;) {
        auto a=code[i];
        switch (Op(a[0]&65535)) {
        case OpBranch: if (a.size()!=2 || !targets.contains(a[1])) return false; break;
        case OpBranchConditional:
            if (a.size()!=4 || !targets.contains(a[2]) || !targets.contains(a[3])) return false;
            break;
        case OpLabel: if (a.size()!=2) return false; targets.insert(a[1]); break;
        case OpLoad: if (a.size()!=4) return false; break;
        case OpPhi: case OpSelect: case OpSelectionMerge: case OpAccessChain: case OpArrayLength:
        case OpCompositeExtract: case OpCompositeConstruct: case OpBitcast: case OpCopyObject:
        case OpBitwiseAnd: case OpBitwiseOr: case OpBitwiseXor: case OpBitFieldUExtract:
        case OpShiftLeftLogical: case OpShiftRightLogical: case OpLogicalAnd: case OpLogicalOr:
        case OpIEqual: case OpINotEqual: case OpULessThan: case OpUGreaterThan:
        case OpIAdd: case OpISub: case OpIMul: case OpFAdd: case OpFMul: break;
        default: return false;
        }
    }
    auto fallback=[&](Id x){return inactive.contains(x)?inactive.at(x):x;};
    for (size_t i=start+21; i<stop; ++i) {
        auto a=code[i];
        if (is(a,OpSelect,6) && a[3]==active) inactive[a[2]]=fallback(a[5]);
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
        if (a.size()!=7 || a[4]!=p[-2][1] || !targets.contains(a[6]) ||
            a[6]==merge || fallback(a[5])!=a[3]) return false;
    }
    // Debug instructions may precede or separate merge Phis. Never take
    // one as proof that all escaping values have already been checked.
    if (after==code.size() || (code[after][0]&65535)==OpLine ||
        (code[after][0]&65535)==OpNoLine) return false;
    size_t next=after;
    while (next+6<code.size() && !self(code.data()+next,p[3][2])) ++next;
    if (next+6>=code.size()) return false;
    // No intermediate value can escape. Literal collisions conservatively
    // decline the optimization. Leave the now-unused input declaration intact.
    std::unordered_set<Id> hidden;
    for (size_t i=0; i<10; ++i) hidden.insert(p[i][2]);
    for (size_t i=13; i<=18; ++i) hidden.insert(p[i][2]);
    for (size_t i=0; i<6; ++i) hidden.insert(code[next+i][2]);
    std::vector<Id> out(words.begin(),words.begin()+5);
    auto copy=[&](Id dst, Id src){out.insert(out.end(),{(4u<<16)|OpCopyObject,b,dst,src});};
    for (size_t i=0; i<code.size(); ++i) {
        auto a=code[i];
        if (i==start) { copy(active,p[0][4]); i+=10; continue; }
        if (i==start+13) { copy(p[17][2],p[12][2]); i+=4; continue; }
        if (i==next) { copy(code[next+6][2],truth); i+=6; continue; }
        if (i!=start+18 && i!=start+20)
            for (auto id:a.subspan(1)) if (hidden.contains(id)) return false;
        if (is(a,OpLoad,4) && a[3]==lane) return false;
        out.insert(out.end(),a.begin(),a.end());
    }
    words.swap(out);
    return true;
}
}
