#pragma once
#include "spirv.hpp"
#include <cstdint>
#include <span>
#include <unordered_set>

namespace bridge {
// Keep separate render passes when a shader can write shared resources.
// Accept stores only through known invocation-local or output pointers.
inline bool independent_quads(std::span<const uint32_t> words, bool dense=false) {
    using namespace spv;
    std::unordered_set<uint32_t> local;
    for (size_t i=5; i<words.size();) {
        auto n=words[i]>>16;
        if (!n || n>words.size()-i) return false;
        auto a=words.subspan(i,n);
        auto op=Op(a[0]&65535);
        // Compute has no raster derivatives.
        if (dense && ((op>=OpDPdx && op<=OpFwidthCoarse) || op==OpImageQueryLod ||
                       op==OpImageSampleImplicitLod || op==OpImageSampleDrefImplicitLod ||
                       op==OpImageSampleProjImplicitLod || op==OpImageSampleProjDrefImplicitLod ||
                       op==OpImageSparseSampleImplicitLod || op==OpImageSparseSampleDrefImplicitLod ||
                       op==OpImageSparseSampleProjImplicitLod || op==OpImageSparseSampleProjDrefImplicitLod)) return false;
        if (op==OpVariable && n>=4 && (a[3]==StorageClassOutput || a[3]==StorageClassPrivate ||
                                       a[3]==StorageClassFunction)) local.insert(a[2]);
        if ((op==OpAccessChain || op==OpInBoundsAccessChain) && n>=4 && local.contains(a[3]))
            local.insert(a[2]);
        if ((op==OpStore && (n<3 || !local.contains(a[1]))) || op==OpCopyMemory ||
            op==OpCopyMemorySized || op==OpImageWrite || (op>=OpAtomicLoad && op<=OpAtomicXor) ||
            op==OpAtomicFlagTestAndSet || op==OpAtomicFlagClear || op==OpAtomicFAddEXT ||
            op==OpAtomicFMinEXT || op==OpAtomicFMaxEXT) return false;
        i+=n;
    }
    return true;
}
}
