#include "uniform_vote.hpp"
#include <stdexcept>
#include <vector>

namespace {
using namespace spv;
using Words = std::vector<uint32_t>;

// A generated logical fragment. shader_data[0] selects a word from a
// second runtime array. Both arms of the bounds check feed the vote.
enum class Case { normal, input, varying_branch, missing_check, extra_use, write, high_word, wrong_scope };
Words module(Case test) {
    Words words{0x07230203,0x00010300,0,64,0};
    auto emit = [&](Op op, std::initializer_list<uint32_t> args) {
        words.push_back(uint32_t((args.size()+1)<<16) | op);
        words.insert(words.end(),args);
    };
    emit(OpCapability,{CapabilityShader});
    emit(OpCapability,{CapabilityGroupNonUniform});
    emit(OpCapability,{CapabilityGroupNonUniformBallot});
    emit(OpMemoryModel,{AddressingModelLogical,MemoryModelGLSL450});
    emit(OpEntryPoint,{ExecutionModelFragment,1,0x6e69616d,0,13});
    emit(OpExecutionMode,{1,ExecutionModeOriginUpperLeft});
    emit(OpDecorate,{6,DecorationArrayStride,4});
    emit(OpDecorate,{7,DecorationBlock});
    emit(OpMemberDecorate,{7,0,DecorationOffset,0});
    emit(OpDecorate,{10,DecorationDescriptorSet,1});
    emit(OpDecorate,{10,DecorationBinding,127});
    emit(OpDecorate,{11,DecorationDescriptorSet,1});
    emit(OpDecorate,{11,DecorationBinding,65});
    emit(OpDecorate,{13,DecorationBuiltIn,BuiltInHelperInvocation});
    emit(OpTypeVoid,{2});
    emit(OpTypeFunction,{3,2});
    emit(OpTypeInt,{4,32,0});
    emit(OpTypeBool,{5});
    emit(OpTypeRuntimeArray,{6,4});
    emit(OpTypeStruct,{7,6});
    emit(OpTypePointer,{8,StorageClassStorageBuffer,7});
    emit(OpTypePointer,{9,StorageClassStorageBuffer,4});
    emit(OpVariable,{8,10,StorageClassStorageBuffer});
    emit(OpVariable,{8,11,StorageClassStorageBuffer});
    emit(OpTypePointer,{12,StorageClassInput,5});
    emit(OpVariable,{12,13,StorageClassInput});
    emit(OpConstant,{4,14,0});
    emit(OpConstant,{4,15,3});
    emit(OpTypeVector,{16,4,4});
    emit(OpFunction,{2,1,FunctionControlMaskNone,3});
    emit(OpLabel,{17});
    emit(OpAccessChain,{9,18,10,14,14});
    emit(OpLoad,{4,19,18});
    emit(OpLoad,{5,20,13});
    emit(OpArrayLength,{4,21,11,0});
    emit(OpULessThan,{5,22,19,21});
    emit(OpSelectionMerge,{23,SelectionControlMaskNone});
    emit(OpBranchConditional,{test==Case::varying_branch ? 20u : 22u,24,25});
    emit(OpLabel,{24});
    emit(OpAccessChain,{9,26,11,14,test==Case::missing_check ? 15u : 19u});
    emit(OpLoad,{4,27,26});
    emit(OpBranch,{23});
    emit(OpLabel,{25});
    emit(OpBranch,{23});
    emit(OpLabel,{23});
    emit(OpPhi,{4,28,27,24,14,25});
    emit(OpINotEqual,{5,29,28,14});
    emit(OpGroupNonUniformBallot,{16,30,test==Case::wrong_scope ? 14u : 15u,
                                  test==Case::input ? 20u : 29u});
    emit(OpCompositeExtract,{4,31,30,0});
    emit(OpCompositeExtract,{4,32,30,test==Case::high_word ? 2u : 1u});
    emit(OpBitwiseOr,{4,33,31,32});
    emit(OpINotEqual,{5,34,33,14});
    if (test==Case::extra_use) emit(OpCopyObject,{4,35,31});
    if (test==Case::write) emit(OpStore,{18,14});
    emit(OpSelectionMerge,{37,SelectionControlMaskNone});
    emit(OpBranchConditional,{34,36,37});
    emit(OpLabel,{36});
    emit(OpBranch,{37});
    emit(OpLabel,{37});
    emit(OpReturn,{});
    emit(OpFunctionEnd,{});
    return words;
}
}

int main() {
    if (!bridge::uniform_vote_safe(module(Case::normal)))
        throw std::runtime_error("rejected uniform bounds-checked vote");
    for (auto test : {Case::input, Case::varying_branch, Case::missing_check, Case::extra_use,
                      Case::write, Case::high_word, Case::wrong_scope})
        if (bridge::uniform_vote_safe(module(test)))
            throw std::runtime_error("accepted unsafe ballot");
}
