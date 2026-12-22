#include "loop_masks.hpp"
#include "quad_profile.hpp"
#include <stdexcept>

namespace {
using namespace spv;
using Words = std::vector<uint32_t>;

// Build a bounded scalar loop. The register Phi carries a previously
// selected value to the next iteration. Only a masked use permits folding.
Words fixture(bool exposed, bool unstable, bool derived) {
    Words w{0x07230203,0x00010300,0,40,0};
    auto emit = [&](Op op,std::initializer_list<uint32_t> args) {
        w.push_back(((args.size()+1)<<16)|op);
        w.insert(w.end(),args);
    };
    emit(OpCapability,{CapabilityShader});
    emit(OpMemoryModel,{AddressingModelLogical,MemoryModelGLSL450});
    emit(OpEntryPoint,{ExecutionModelFragment,10,0x6e69616d,0,6,7});
    emit(OpExecutionMode,{10,ExecutionModeOriginUpperLeft});
    emit(OpDecorate,{6,DecorationBuiltIn,BuiltInHelperInvocation});
    emit(OpDecorate,{7,DecorationLocation,0});
    emit(OpTypeVoid,{1});
    emit(OpTypeBool,{2});
    emit(OpTypeInt,{3,32,0});
    emit(OpTypePointer,{4,StorageClassInput,2});
    emit(OpTypePointer,{5,StorageClassOutput,3});
    emit(OpVariable,{4,6,StorageClassInput});
    emit(OpVariable,{5,7,StorageClassOutput});
    emit(OpConstant,{3,8,0});
    emit(OpConstant,{3,9,1});
    emit(OpConstant,{3,29,4});
    emit(OpTypeFunction,{11,1});
    emit(OpFunction,{1,10,FunctionControlMaskNone,11});
    emit(OpLabel,{12});
    emit(OpLoad,{2,13,6});
    if (derived) {
        emit(OpSelect,{3,27,13,9,8});
        emit(OpIEqual,{2,14,27,8});
    } else emit(OpLogicalNot,{2,14,13});
    emit(OpBranch,{15});
    emit(OpLabel,{15});
    emit(OpPhi,{3,16,8,12,21,19});
    emit(OpPhi,{3,17,8,12,22,19});
    emit(OpULessThan,{2,18,17,29});
    emit(OpLoopMerge,{20,19,LoopControlMaskNone});
    emit(OpBranchConditional,{18,23,20});
    emit(OpLabel,{23});
    emit(OpIAdd,{3,24,16,9});
    emit(OpIEqual,{2,28,17,8});
    const uint32_t predicate=unstable ? 28 : 14;
    emit(OpSelect,{3,21,predicate,24,16});
    emit(OpBranch,{19});
    emit(OpLabel,{19});
    emit(OpIAdd,{3,22,17,9});
    emit(OpBranch,{15});
    emit(OpLabel,{20});
    emit(OpSelect,{3,25,14,16,exposed ? 16u : 8u});
    emit(OpStore,{7,25});
    emit(OpReturn,{});
    emit(OpFunctionEnd,{});
    return w;
}
}
int main() {
    for (bool exposed:{true,false}) for (bool unstable:{true,false}) for (bool derived:{true,false}) {
        auto w=fixture(exposed,unstable,derived);
        if (!bridge::independent_quads(w)) throw std::runtime_error("local loop rejected");
        auto derivative=w;
        derivative.insert(derivative.end(),{(4u<<16)|OpDPdx,3,30,8});
        if (!bridge::independent_quads(derivative) || bridge::independent_quads(derivative,true))
            throw std::runtime_error("incorrect raster derivative profile");
        auto external=w;
        external.insert(external.end(),{(3u<<16)|OpStore,31,8});
        if (bridge::independent_quads(external)) throw std::runtime_error("external write batched");
        auto original=w;
        auto changed=bridge::simplify_loop_masks(w);
        if (exposed || unstable) {
            if (changed || w!=original) throw std::runtime_error("escaped or unstable mask changed");
        } else {
            if (changed!=1 || original.size()!=w.size()+2 || bridge::simplify_loop_masks(w))
                throw std::runtime_error("loop mask not simplified exactly once");
            bool copied=false;
            for (size_t i=5;i<w.size();i+=w[i]>>16)
                if ((w[i]&65535)==OpCopyObject && w[i+2]==21 && w[i+3]==24) copied=true;
            if (!copied) throw std::runtime_error("wrong register substitution");
        }
    }
}
