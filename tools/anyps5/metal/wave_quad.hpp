#pragma once
#include "spirv.hpp"
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>
#include <unordered_map>
#include "quad_profile.hpp"

namespace bridge {
// Each aligned raster quad maps to its own sparse guest wave64. Compute
// guest lanes from pixel parity, independently of Metal SIMD lane order.
inline std::vector<uint32_t> wave_quad(std::span<const uint32_t> words, unsigned base, bool packed = false) {
    using namespace spv;
    using Id = uint32_t;
    auto check = [](bool ok) { if (!ok) throw std::runtime_error("unsupported wave quad profile"); };
    check(words.size()>=5 && words[0]==0x07230203 && base<64 && !(base%4));
    Id u{}, f{}, b{}, vec{}, ptr{}, position{}, helper{}, lane{}, scope{};
    bool ballot{}, fragment{}, logical{}, shuffle{};
    using Inst = std::span<const Id>;
    std::unordered_map<Id,Inst> def;
    auto get = [&](Id id, Op op) {
        check(def.contains(id) && (def.at(id)[0]&65535)==op);
        return def.at(id);
    };
    auto literal = [&](Id id) {
        auto inst=get(id,OpConstant);
        check(inst[1]==u);
        return inst[3];
    };
    // Only intra-quad DPP selectors or first-active-lane reads. Do not
    // truncate a potentially cross-quad source index to its low bits.
    auto local_source = [&](Id id) {
        check(def.contains(id));
        if ((def.at(id)[0]&65535)==OpSelect) {
            auto sel=get(id,OpSelect);
            auto first=get(sel[4],OpGroupNonUniformBallotFindLSB);
            auto ballotInst=get(first[4],OpGroupNonUniformBallot);
            check(literal(sel[5])==0 && def.contains(ballotInst[4]));
            if ((def.at(ballotInst[4])[0]&65535)!=OpConstantTrue) {
                auto eq=get(ballotInst[4],OpIEqual);
                auto pred=get(eq[3],OpSelect);
                check(literal(eq[4])==0 && literal(pred[4])==1 && literal(pred[5])==0 &&
                      get(pred[3],OpLoad)[3]==helper);
            }
            auto valid=get(sel[3],OpINotEqual);
            auto pair=get(valid[3],OpBitwiseOr);
            auto low=get(pair[3],OpCompositeExtract), high=get(pair[4],OpCompositeExtract);
            check(literal(valid[4])==0 && low[3]==first[4] && high[3]==first[4] &&
                  low[4]==0 && high[4]==1);
            return;
        }
        auto source=get(id,OpBitwiseOr);
        auto group=get(source[3],OpBitwiseAnd), slot=get(source[4],OpBitwiseAnd);
        auto shift=get(slot[3],OpShiftRightLogical);
        auto scale=get(shift[4],OpIMul);
        auto parity=get(scale[3],OpBitwiseAnd);
        check(group[3]==parity[3] && lane && get(group[3],OpLoad)[3]==lane &&
              literal(group[4])==~3u && literal(slot[4])==3 && literal(parity[4])==3 &&
              literal(scale[4])==2 && literal(shift[3])<=255);
    };
    auto walk = [&](auto visit) {
        for (size_t i=5; i<words.size();) {
            auto n = words[i]>>16;
            check(n && n<=words.size()-i);
            visit(Op(words[i]&65535),words.subspan(i,n));
            i+=n;
        }
    };
    walk([&](Op op, auto a) {
        switch (op) {
        case OpCapability:
            if (a[1]>=CapabilityGroupNonUniform && a[1]<=CapabilityGroupNonUniformQuad)
                check(a[1]==CapabilityGroupNonUniform || a[1]==CapabilityGroupNonUniformBallot ||
                      a[1]==CapabilityGroupNonUniformShuffle);
            check(a[1]!=CapabilityPhysicalStorageBufferAddresses);
            break;
        case OpMemoryModel: logical=a[1]==AddressingModelLogical; break;
        case OpEntryPoint: check(!fragment && a[1]==ExecutionModelFragment); fragment=true; break;
        case OpDecorate:
            if (a[2]==DecorationBuiltIn) {
                if (a[3]==BuiltInHelperInvocation) helper=a[1];
                else if (a[3]==BuiltInFragCoord) position=a[1];
                else if (a[3]==BuiltInSubgroupLocalInvocationId) lane=a[1];
                else check(a[3]==BuiltInFragDepth);
            }
            break;
        case OpMemberDecorate: check(a[3]!=DecorationBuiltIn); break;
        case OpTypeInt: if (a[2]==32 && !a[3]) u=a[1]; break;
        case OpTypeBool: b=a[1]; break;
        case OpTypeFloat: if (a[2]==32) f=a[1]; break;
        case OpTypeVector: if (a[2]==f && a[3]==4) vec=a[1]; break;
        case OpTypePointer: if (a[2]==StorageClassInput && a[3]==vec) ptr=a[1]; break;
        case OpGroupNonUniformShuffle:
            check(a[1]==u && literal(a[3])==ScopeSubgroup);
            local_source(a[5]);
            shuffle=true;
            break;
        case OpGroupNonUniformBallotFindLSB:
            check(a[1]==u && literal(a[3])==ScopeSubgroup);
            get(a[4],OpGroupNonUniformBallot);
            def[a[2]]=a;
            break;
        case OpConstantTrue: case OpLoad: case OpBitwiseAnd: case OpBitwiseOr:
        case OpIEqual: case OpIMul: case OpShiftRightLogical: case OpSelect: case OpINotEqual:
        case OpCompositeExtract:
            def[a[2]]=a;
            break;
        case OpConstant: def[a[2]]=a; if (a[1]==u && a[3]==ScopeSubgroup) scope=a[2]; break;
        case OpGroupNonUniformBallot: check(literal(a[3])==ScopeSubgroup); ballot=true; def[a[2]]=a; break;
        default:
            check(op<OpGroupNonUniformElect || op>OpGroupNonUniformQuadSwap);
        }
    });
    check(u && f && b && helper && scope && ballot && fragment && logical);
    std::vector<Id> result(words.begin(), words.begin()+5);
    auto alloc = [&]() { return result[3]++; };
    auto emit = [&](Op op, std::initializer_list<Id> a) {
        result.push_back(((a.size()+1)<<16)|op);
        result.insert(result.end(),a);
    };
    Id coord=position?position:alloc(), zero=alloc(), one=alloc(), offset=alloc(), bits[4], indices[4];
    auto parity = [&]() {
        Id pos=alloc(), xy[2];
        emit(OpLoad,{vec,pos,coord});
        for (Id i=0; i<2; ++i) {
            Id component=alloc(), pixel=alloc();
            xy[i]=alloc();
            emit(OpCompositeExtract,{f,component,pos,i});
            emit(OpConvertFToU,{u,pixel,component});
            emit(OpBitwiseAnd,{u,xy[i],pixel,one});
        }
        Id y=alloc(), index=alloc();
        emit(OpShiftLeftLogical,{u,y,xy[1],one});
        emit(OpBitwiseOr,{u,index,xy[0],y});
        return index;
    };
    emit(OpCapability,{CapabilityGroupNonUniformVote});
    if (shuffle || packed) emit(OpCapability,{CapabilityGroupNonUniformArithmetic});
    bool annotated{}, declared{};
    walk([&](Op op, auto a) {
        if (!position && op==OpEntryPoint) {
            result.push_back(a[0]+(1u<<16));
            result.insert(result.end(),a.begin()+1,a.end());
            result.push_back(coord);
            return;
        }
        if (!position && !annotated && op==OpDecorate) {
            emit(OpDecorate,{coord,DecorationBuiltIn,BuiltInFragCoord});
            annotated=true;
        }
        if (!declared && op==OpFunction) {
            if (!vec) { vec=alloc(); emit(OpTypeVector,{vec,f,4}); }
            if (!ptr) { ptr=alloc(); emit(OpTypePointer,{ptr,StorageClassInput,vec}); }
            if (!position) emit(OpVariable,{ptr,coord,StorageClassInput});
            emit(OpConstant,{u,zero,0});
            emit(OpConstant,{u,one,1});
            emit(OpConstant,{u,offset,base});
            for (Id i=0; i<4; ++i) {
                bits[i]=alloc(); indices[i]=alloc();
                emit(OpConstant,{u,bits[i],1u<<((base+i)%32)});
                emit(OpConstant,{u,indices[i],i});
            }
            declared=true;
        }
        if (op==OpLoad && lane && a[3]==lane) {
            check(a.size()==4 && a[1]==u);
            emit(OpBitwiseOr,{u,a[2],parity(),offset});
            return;
        }
        if (lane && declared)
            for (size_t i=1; i<a.size(); ++i) {
                // Literal GLSL opcode and image operand mask are not IDs.
                if ((op==OpExtInst && i==4) || (op==OpImageSampleExplicitLod && i==5) ||
                    (op==OpImageSampleDrefExplicitLod && i==6)) continue;
                check(a[i]!=lane); // no pointer escapes
            }
        if (op==OpGroupNonUniformBallotFindLSB) {
            // A native implementation may ignore bits above its SIMD
            // width. Explicitly select the guest word and scan the quartet.
            Id word=alloc(), first=zero;
            emit(OpCompositeExtract,{u,word,a[4],base/32});
            for (int i=3; i>=0; --i) {
                Id bit=alloc(), set=alloc(), next=alloc();
                emit(OpBitwiseAnd,{u,bit,word,bits[i]});
                emit(OpINotEqual,{b,set,bit,zero});
                emit(OpSelect,{u,next,set,indices[i],first});
                first=next;
            }
            emit(OpBitwiseOr,{u,a[2],first,offset});
            return;
        }
        if (op==OpGroupNonUniformShuffle) {
            Id index=parity(), h=alloc(), live=alloc(), value=zero;
            emit(OpLoad,{b,h,helper});
            emit(OpLogicalNot,{b,live,h});
            // Gather before the per-lane select. Only the owner contributes
            // to each OR. As for the input SPIR-V, sources must be active.
            for (Id i=0; i<4; ++i) {
                Id eq=alloc(), owner=alloc(), src=alloc(), gathered=alloc();
                Id guest=alloc(), match=alloc(), next=i==3?a[2]:alloc();
                emit(OpIEqual,{b,eq,index,indices[i]});
                emit(OpLogicalAnd,{b,owner,eq,live});
                emit(OpSelect,{u,src,owner,a[4],zero});
                emit(OpGroupNonUniformBitwiseOr,{u,gathered,scope,GroupOperationReduce,src});
                emit(OpBitwiseOr,{u,guest,indices[i],offset});
                emit(OpIEqual,{b,match,a[5],guest});
                // An OpSelect of the gathered value can inline simd_or
                // into a divergent ternary. Keep the collective eager.
                Id selected=alloc(), keep=alloc();
                emit(OpSelect,{u,keep,match,one,zero});
                emit(OpIMul,{u,selected,gathered,keep});
                emit(OpBitwiseOr,{u,next,value,selected});
                value=next;
            }
            return;
        }
        if (op==OpGroupNonUniformBallot) {
            Id index=parity(), h=alloc(), live=alloc(), vote=alloc(), mask=zero;
            emit(OpLoad,{b,h,helper});
            emit(OpLogicalNot,{b,live,h});
            emit(OpLogicalAnd,{b,vote,a[4],live});
            if (packed) {
                // Contribute one bit per live pixel. The Metal backend scopes
                // this reduction to a raster quad, never an entire SIMD group.
                Id value=alloc(), shifted=alloc();
                mask=alloc();
                emit(OpSelect,{u,value,vote,bits[0],zero});
                emit(OpShiftLeftLogical,{u,shifted,value,index});
                emit(OpGroupNonUniformBitwiseOr,{u,mask,scope,GroupOperationReduce,shifted});
            } else for (Id i=0; i<4; ++i) {
                Id equal=alloc(), selected=alloc(), any=alloc(), bit=alloc(), next=alloc();
                emit(OpIEqual,{b,equal,index,indices[i]});
                emit(OpLogicalAnd,{b,selected,equal,vote});
                emit(OpGroupNonUniformAny,{b,any,scope,selected});
                emit(OpSelect,{u,bit,any,bits[i],zero});
                emit(OpBitwiseOr,{u,next,mask,bit});
                mask=next;
            }
            emit(OpCompositeConstruct,{a[1],a[2],base<32?mask:zero,base<32?zero:mask,zero,zero});
            return;
        }
        result.insert(result.end(),a.begin(),a.end());
    });
    return result;
}
}
