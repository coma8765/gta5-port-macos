#include "vertex_vote.hpp"
#include <stdexcept>

namespace {
using namespace spv;
using Words = std::vector<uint32_t>;
enum class Case { valid, lane, other_bit, branch, leaked_mask, store, wrong_value,
                  debug_before_phi, debug_between_phis, loop, wrong_scope,
                  retest, unrelated, conjunction, different_mask, split, high_escape, split_varying, uniform, varying_index, varying_branch, writable, twin, unequal, varying_operand, relaxed,
                  combined, combined_escape, helper_store, stalled_counter, reversed_loop,
                  wrong_bound, nested_call, second_wrong_value, leaked_any, imported_helper };

Words fixture(Case c) {
    const bool combined=c>=Case::combined;
    const bool retest=c==Case::retest || c==Case::unrelated;
    const bool split=c>=Case::split && c<=Case::split_varying;
    const bool uniform=c>=Case::uniform && !combined;
    Words w{0x07230203,0x00010300,0,200,0};
    auto emit=[&](Op op, std::initializer_list<uint32_t> args) {
        w.push_back(((args.size()+1)<<16)|op);
        w.insert(w.end(),args);
    };
    emit(OpCapability,{CapabilityShader});
    emit(OpCapability,{CapabilityGroupNonUniform});
    emit(OpCapability,{CapabilityGroupNonUniformBallot});
    if (c==Case::imported_helper) emit(OpCapability,{CapabilityLinkage});
    emit(OpMemoryModel,{AddressingModelLogical,MemoryModelGLSL450});
    emit(OpEntryPoint,{ExecutionModelVertex,20,0x6e69616d,0,7,8,60});
    emit(OpDecorate,{60,DecorationBuiltIn,BuiltInVertexIndex});
    if (uniform) {
        emit(OpDecorate,{61,DecorationArrayStride,4});
        emit(OpDecorate,{62,DecorationBlock});
        emit(OpMemberDecorate,{62,0,DecorationOffset,0});
        emit(OpDecorate,{65,DecorationDescriptorSet,0});
        emit(OpDecorate,{65,DecorationBinding,0});
    }
    if (c==Case::relaxed) emit(OpDecorate,{84,DecorationRelaxedPrecision});
    emit(OpDecorate,{7,DecorationBuiltIn,BuiltInSubgroupLocalInvocationId});
    emit(OpDecorate,{8,DecorationLocation,0});
    if (c==Case::imported_helper)
        emit(OpDecorate,{40,DecorationLinkageAttributes,0x00706d69,LinkageTypeImport}); // "imp"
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
    emit(OpVariable,{5,60,StorageClassInput});
    if (uniform) {
        emit(OpTypeFloat,{76,32});
        emit(OpTypeRuntimeArray,{61,2});
        emit(OpTypeStruct,{62,61});
        emit(OpTypePointer,{63,StorageClassStorageBuffer,62});
        emit(OpTypePointer,{64,StorageClassStorageBuffer,2});
        emit(OpVariable,{63,65,StorageClassStorageBuffer});
    }
    if (combined) {
        emit(OpConstant,{2,16,4});
        emit(OpTypeFunction,{17,2});
    }
    if (c==Case::imported_helper) {
        emit(OpFunction,{2,40,FunctionControlMaskNone,17});
        emit(OpFunctionEnd,{});
    }
    emit(OpFunction,{1,20,FunctionControlMaskNone,15});
    emit(OpLabel,{21});
    // Exercise masked-body validation with a genuine lane-varying
    // predicate. Constant predicates may take the uniform route.
    emit(OpLoad,{2,66,60});
    if (uniform) {
        // Uniformly bounds-checked buffer value with a zero fallback.
        emit(OpArrayLength,{2,67,65,0});
        emit(OpULessThan,{3,68,c==Case::varying_branch?66u:9u,67});
        emit(OpSelectionMerge,{71,0});
        emit(OpBranchConditional,{68,69,70});
        emit(OpLabel,{69});
        emit(OpAccessChain,{64,72,65,9,c==Case::varying_index?66u:9u});
        emit(OpLoad,{2,73,72});
        if (c==Case::writable) emit(OpStore,{72,10});
        emit(OpBranch,{71});
        emit(OpLabel,{70});
        emit(OpBranch,{71});
        emit(OpLabel,{71});
        emit(OpPhi,{2,74,73,69,9,70});
        if (c>=Case::twin && c<=Case::relaxed) {
            emit(OpULessThan,{3,77,66,10});
            emit(OpSelectionMerge,{80,0});
            emit(OpBranchConditional,{77,78,79});
            emit(OpLabel,{78});
            emit(OpBitcast,{76,81,74});
            emit(OpBitcast,{76,82,9});
            emit(OpFOrdLessThan,{3,83,81,82});
            emit(OpBranch,{80});
            emit(OpLabel,{79});
            emit(OpBitcast,{76,84,c==Case::varying_operand?66u:74u});
            emit(OpBitcast,{76,85,c==Case::unequal?10u:9u});
            emit(OpFOrdLessThan,{3,86,84,85});
            emit(OpBranch,{80});
            emit(OpLabel,{80});
            emit(OpPhi,{3,22,83,78,86,79});
        } else emit(OpULessThan,{3,22,74,10});
    } else emit(combined?OpUGreaterThan:OpULessThan,{3,22,66,10});
    emit(OpGroupNonUniformBallot,{4,100,c==Case::wrong_scope?10u:13u,22});
    emit(OpCompositeExtract,{2,101,100,0});
    emit(OpGroupNonUniformBallot,{4,102,13,14});
    emit(OpCompositeExtract,{2,103,102,0});
    if (combined) emit(OpBitwiseAnd,{2,90,101,103});
    if (split) {
        emit(OpCompositeExtract,{2,81,100,1});
        emit(OpNot,{2,82,101});
        emit(OpNot,{2,83,81});
        emit(OpSelectionMerge,{86,0});
        emit(OpBranchConditional,{22,84,85});
        emit(OpLabel,{84});
        emit(OpBranch,{86});
        emit(OpLabel,{85});
        emit(OpBranch,{86});
        emit(OpLabel,{86});
        emit(OpPhi,{2,87,82,84,c==Case::split_varying?10u:103u,85});
        if (c==Case::high_escape) emit(OpStore,{8,83});
    }
    auto test=[&](uint32_t first, uint32_t mask) {
        emit(OpLoad,{2,first,7});
        emit(OpULessThan,{3,first+1,first,12});
        emit(OpSelect,{2,first+2,first+1,mask,split && first==104?83u:9u});
        emit(OpBitwiseAnd,{2,first+3,first,c==Case::other_bit?10u:11u});
        emit(OpShiftRightLogical,{2,first+4,first+2,first+3});
        emit(OpBitwiseAnd,{2,first+5,first+4,10});
        emit(OpINotEqual,{3,first+6,first+5,9});
    };
    test(104,split?87:combined?90:101);
    emit(OpLogicalNot,{3,111,110});
    emit(OpLogicalNot,{3,112,111});
    emit(OpGroupNonUniformBallot,{4,113,13,112});
    emit(OpCompositeExtract,{2,114,113,0});
    emit(OpCompositeExtract,{2,115,113,1});
    emit(OpBitwiseOr,{2,116,114,115});
    emit(OpINotEqual,{3,117,116,9});
    emit(OpLogicalNot,{3,118,117});
    emit(OpSelectionMerge,{24,0});
    emit(OpBranchConditional,{118,uniform?75u:24u,23});
    emit(OpLabel,{23});
    if (c==Case::store) emit(OpStore,{8,9});
    if (retest) {
        emit(OpGroupNonUniformBallot,{4,150,13,14});
        emit(OpCompositeExtract,{2,151,150,0});
        emit(OpBitwiseAnd,{2,152,c==Case::unrelated?103u:101u,151});
        test(153,152);
    }
    const bool conjunction=c==Case::conjunction || c==Case::different_mask;
    if (conjunction) {
        emit(OpSelectionMerge,{171,0});
        emit(OpSwitch,{66,170});
        emit(OpLabel,{170});
        emit(OpBranch,{171});
        emit(OpLabel,{171});
        emit(OpLogicalAnd,{3,172,c==Case::different_mask?14u:110u,14});
    }
    const bool debug=c==Case::debug_before_phi || c==Case::debug_between_phis;
    if (combined) emit(OpFunctionCall,{2,91,40});
    emit(OpSelect,{2,25,c==Case::branch?14u:retest?159u:conjunction?172u:110u,combined?91u:10u,(c==Case::wrong_value || debug)?10u:9u});
    emit(OpBranch,{c==Case::loop?23u:24u});
    if (uniform) {
        emit(OpLabel,{75});
        emit(OpBranch,{24});
    }
    emit(OpLabel,{24});
    if (c==Case::debug_between_phis) emit(OpPhi,{2,28,9,21,9,23});
    if (debug) emit(OpNoLine,{});
    emit(OpPhi,{2,26,uniform?10u:9u,uniform?75u:split?86u:21u,25,conjunction?171u:23u});
    if (combined) {
        emit(OpLogicalAnd,{3,130,110,14});
        emit(OpLogicalNot,{3,131,130});
        emit(OpLogicalNot,{3,132,131});
        emit(OpGroupNonUniformBallot,{4,133,13,132});
        emit(OpCompositeExtract,{2,134,133,0});
        emit(OpCompositeExtract,{2,135,133,1});
        emit(OpBitwiseOr,{2,136,134,135});
        emit(OpINotEqual,{3,137,136,9});
        emit(OpLogicalNot,{3,138,137});
        emit(OpSelectionMerge,{29,0});
        emit(OpBranchConditional,{138,29,28});
        emit(OpLabel,{28});
        emit(OpSelect,{2,139,130,10,c==Case::second_wrong_value?9u:26u});
        emit(OpBranch,{29});
        emit(OpLabel,{29});
        emit(OpPhi,{2,140,26,24,139,28});
        if (c==Case::combined_escape) emit(OpStore,{8,90});
        if (c==Case::leaked_any) emit(OpSelect,{2,141,137,10,9});
    }
    test(120,103);
    if (c==Case::lane) emit(OpStore,{8,104});
    if (c==Case::leaked_mask) emit(OpStore,{8,101});
    emit(OpSelect,{2,27,126,combined?140u:26u,9});
    emit(OpStore,{8,27});
    emit(OpReturn,{});
    emit(OpFunctionEnd,{});
    if (combined && c!=Case::imported_helper) {
        emit(OpFunction,{2,40,FunctionControlMaskNone,17});
        emit(OpLabel,{41});
        emit(OpBranch,{42});
        emit(OpLabel,{42});
        emit(OpPhi,{2,43,9,41,44,45});
        emit(OpULessThan,{3,46,43,c==Case::wrong_bound?12u:16u});
        emit(OpLoopMerge,{47,45,0});
        if (c==Case::reversed_loop) emit(OpBranchConditional,{46,47,48});
        else emit(OpBranchConditional,{46,48,47});
        emit(OpLabel,{48});
        if (c==Case::helper_store) emit(OpStore,{8,9});
        if (c==Case::nested_call) emit(OpFunctionCall,{2,49,50});
        emit(OpBranch,{45});
        emit(OpLabel,{45});
        emit(OpIAdd,{2,44,43,c==Case::stalled_counter?9u:10u});
        emit(OpBranch,{42});
        emit(OpLabel,{47});
        emit(OpReturnValue,{43});
        emit(OpFunctionEnd,{});
        if (c==Case::nested_call) {
            emit(OpFunction,{2,50,FunctionControlMaskNone,17});
            emit(OpLabel,{51});
            emit(OpReturnValue,{10});
            emit(OpFunctionEnd,{});
        }
    }
    return w;
}
}

int main() {
    for (auto c : {Case::lane,Case::other_bit,Case::branch,Case::leaked_mask,Case::store,
                   Case::wrong_value,Case::debug_before_phi,Case::debug_between_phis,
                   Case::unequal,Case::varying_operand,Case::relaxed,Case::different_mask,
                   Case::unrelated,Case::high_escape,Case::split_varying,Case::varying_index,Case::varying_branch,Case::writable,
                   Case::loop,Case::wrong_scope,Case::combined_escape,Case::helper_store,
                   Case::stalled_counter,Case::reversed_loop,Case::wrong_bound,Case::nested_call,
                   Case::second_wrong_value,Case::leaked_any,Case::imported_helper}) {
        auto words=fixture(c);
        auto original=words;
        if (bridge::simplify_vertex_vote(words) || words!=original)
            throw std::runtime_error("unsafe or partial vote rewrite");
    }
    auto words=fixture(Case::retest);
    if (!bridge::simplify_vertex_vote(words)) throw std::runtime_error("nested mask retest rejected");
    words=fixture(Case::uniform);
    if (!bridge::simplify_vertex_vote(words)) throw std::runtime_error("uniform branch rejected");
    words=fixture(Case::twin);
    if (!bridge::simplify_vertex_vote(words)) throw std::runtime_error("identical predicates rejected");
    words=fixture(Case::conjunction);
    if (!bridge::simplify_vertex_vote(words)) throw std::runtime_error("nested conjunction rejected");
    words=fixture(Case::split);
    if (!bridge::simplify_vertex_vote(words)) throw std::runtime_error("split mask rejected");
    bool inverted=false, merged=false;
    for (size_t i=5;i<words.size();i+=words[i]>>16) {
        const auto op=Op(words[i]&65535);
        if ((op==OpLoad && words[i+3]==7) || op==OpGroupNonUniformBallot || op==OpNot)
            throw std::runtime_error("split mask survived");
        if (op==OpLogicalNot && words[i+2]==82) inverted=words[i+1]==3 && words[i+3]==22;
        if (op==OpPhi && words[i+2]==87)
            merged=words[i+1]==3 && words[i+3]==82 && words[i+4]==84 && words[i+5]==14 && words[i+6]==85;
    }
    if (!inverted || !merged) throw std::runtime_error("wrong mask edge");
    words=fixture(Case::valid);
    if (!bridge::simplify_vertex_vote(words) || bridge::simplify_vertex_vote(words))
        throw std::runtime_error("expected one vote rewrite");
    unsigned copies=0;
    for (size_t i=5;i<words.size();i+=words[i]>>16) {
        auto op=Op(words[i]&65535);
        if ((op==OpLoad && words[i+3]==7) || op==OpGroupNonUniformBallot)
            throw std::runtime_error("lane read or vote survived");
        if (op==OpCopyObject) {
            const auto dst=words[i+2],src=words[i+3];
            if (!((dst==110 && src==22) || (dst==117 && src==112) || (dst==126 && src==14)))
                throw std::runtime_error("wrong local predicate");
            ++copies;
        }
    }
    if (copies!=3) throw std::runtime_error("missing local predicate");
    words=fixture(Case::combined);
    if (!bridge::simplify_vertex_vote(words)) throw std::runtime_error("combined proof rejected");
    bool intersection=false, own=false, first=false, second=false;
    for (size_t i=5;i<words.size();i+=words[i]>>16) {
        const auto op=Op(words[i]&65535);
        if ((op==OpLoad && words[i+3]==7) || op==OpGroupNonUniformBallot)
            throw std::runtime_error("combined vote survived");
        if (op==OpLogicalAnd && words[i+2]==90)
            intersection=words[i+1]==3 && words[i+3]==22 && words[i+4]==14;
        if (op==OpCopyObject) {
            const auto dst=words[i+2], src=words[i+3];
            own |= dst==110 && src==90;
            first |= dst==117 && src==112;
            second |= dst==137 && src==132;
        }
    }
    if (!intersection || !own || !first || !second)
        throw std::runtime_error("wrong combined predicates");
}
