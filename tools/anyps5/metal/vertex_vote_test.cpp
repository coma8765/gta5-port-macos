#include "vertex_vote.hpp"
#include <stdexcept>

namespace {
using namespace spv;
using Words = std::vector<uint32_t>;
enum class Case { valid, lane, other_bit, branch, leaked_mask, store, wrong_value,
                  debug_before_phi, debug_between_phis, loop, wrong_scope };

Words fixture(Case c) {
    Words w{0x07230203,0x00010300,0,200,0};
    auto emit=[&](Op op, std::initializer_list<uint32_t> args) {
        w.push_back(((args.size()+1)<<16)|op);
        w.insert(w.end(),args);
    };
    emit(OpCapability,{CapabilityShader});
    emit(OpCapability,{CapabilityGroupNonUniform});
    emit(OpCapability,{CapabilityGroupNonUniformBallot});
    emit(OpMemoryModel,{AddressingModelLogical,MemoryModelGLSL450});
    emit(OpEntryPoint,{ExecutionModelVertex,20,0x6e69616d,0,7,8});
    emit(OpDecorate,{7,DecorationBuiltIn,BuiltInSubgroupLocalInvocationId});
    emit(OpDecorate,{8,DecorationLocation,0});
    emit(OpTypeVoid,{1});
    emit(OpTypeInt,{2,32,0});
    emit(OpTypeBool,{3});
    emit(OpTypeVector,{4,2,4});
    emit(OpTypePointer,{5,StorageClassInput,2});
    emit(OpTypePointer,{6,StorageClassOutput,2});
    emit(OpVariable,{5,7,StorageClassInput});
    emit(OpVariable,{6,8,StorageClassOutput});
    emit(OpConstant,{2,9,0});
    emit(OpConstant,{2,10,1});
    emit(OpConstant,{2,11,31});
    emit(OpConstant,{2,12,32});
    emit(OpConstant,{2,13,ScopeSubgroup});
    emit(OpConstantTrue,{3,14});
    emit(OpTypeFunction,{15,1});
    emit(OpFunction,{1,20,FunctionControlMaskNone,15});
    emit(OpLabel,{21});
    emit(OpULessThan,{3,22,9,10});
    emit(OpGroupNonUniformBallot,{4,100,c==Case::wrong_scope?10u:13u,22});
    emit(OpCompositeExtract,{2,101,100,0});
    emit(OpGroupNonUniformBallot,{4,102,13,14});
    emit(OpCompositeExtract,{2,103,102,0});
    auto test=[&](uint32_t first, uint32_t mask) {
        emit(OpLoad,{2,first,7});
        emit(OpULessThan,{3,first+1,first,12});
        emit(OpSelect,{2,first+2,first+1,mask,9});
        emit(OpBitwiseAnd,{2,first+3,first,c==Case::other_bit?10u:11u});
        emit(OpShiftRightLogical,{2,first+4,first+2,first+3});
        emit(OpBitwiseAnd,{2,first+5,first+4,10});
        emit(OpINotEqual,{3,first+6,first+5,9});
    };
    test(104,101);
    emit(OpLogicalNot,{3,111,110});
    emit(OpLogicalNot,{3,112,111});
    emit(OpGroupNonUniformBallot,{4,113,13,112});
    emit(OpCompositeExtract,{2,114,113,0});
    emit(OpCompositeExtract,{2,115,113,1});
    emit(OpBitwiseOr,{2,116,114,115});
    emit(OpINotEqual,{3,117,116,9});
    emit(OpLogicalNot,{3,118,117});
    emit(OpSelectionMerge,{24,0});
    emit(OpBranchConditional,{118,24,23});
    emit(OpLabel,{23});
    if (c==Case::store) emit(OpStore,{8,9});
    const bool debug=c==Case::debug_before_phi || c==Case::debug_between_phis;
    emit(OpSelect,{2,25,c==Case::branch?14u:110u,10,(c==Case::wrong_value || debug)?10u:9u});
    emit(OpBranch,{c==Case::loop?23u:24u});
    emit(OpLabel,{24});
    if (c==Case::debug_between_phis) emit(OpPhi,{2,28,9,21,9,23});
    if (debug) emit(OpNoLine,{});
    emit(OpPhi,{2,26,9,21,25,23});
    test(120,103);
    if (c==Case::lane) emit(OpStore,{8,104});
    if (c==Case::leaked_mask) emit(OpStore,{8,101});
    emit(OpSelect,{2,27,126,26,9});
    emit(OpStore,{8,27});
    emit(OpReturn,{});
    emit(OpFunctionEnd,{});
    return w;
}
}

int main() {
    for (auto c : {Case::lane,Case::other_bit,Case::branch,Case::leaked_mask,Case::store,
                   Case::wrong_value,Case::debug_before_phi,Case::debug_between_phis,
                   Case::loop,Case::wrong_scope}) {
        auto words=fixture(c);
        auto original=words;
        if (bridge::simplify_vertex_vote(words) || words!=original)
            throw std::runtime_error("unsafe or partial vote rewrite");
    }
    auto words=fixture(Case::valid);
    if (!bridge::simplify_vertex_vote(words) || bridge::simplify_vertex_vote(words))
        throw std::runtime_error("expected one vote rewrite");
    unsigned copies=0;
    for (size_t i=5;i<words.size();i+=words[i]>>16) {
        auto op=Op(words[i]&65535);
        if (op==OpLoad || op==OpGroupNonUniformBallot)
            throw std::runtime_error("lane read or vote survived");
        if (op==OpCopyObject) {
            const auto dst=words[i+2],src=words[i+3];
            if (!((dst==110 && src==22) || (dst==117 && src==112) || (dst==126 && src==14)))
                throw std::runtime_error("wrong local predicate");
            ++copies;
        }
    }
    if (copies!=3) throw std::runtime_error("missing local predicate");
}
