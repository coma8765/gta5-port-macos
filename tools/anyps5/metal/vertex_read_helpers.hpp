#pragma once
#include "spirv.hpp"
#include "GLSL.std.450.h"
#include <span>
#include <unordered_set>

namespace bridge {
inline bool pure_vertex_ext(std::span<const uint32_t> a) {
    // The enclosing pass has checked every import is GLSL.std.450.
    if (a.size() < 6) return false;
    switch (a[4]) {
    case GLSLstd450InverseSqrt: case GLSLstd450UMin: case GLSLstd450FindUMsb:
    case GLSLstd450Fma: case GLSLstd450FAbs: case GLSLstd450RoundEven:
    case GLSLstd450Sin: case GLSLstd450Cos: case GLSLstd450Sqrt:
    case GLSLstd450Fract: case GLSLstd450Log2: case GLSLstd450Exp2:
        return true;
    default: return false;
    }
}

// A skipped call must terminate and leave only an SSA result. Accept leaf
// functions with forward branches and at most one canonical counting loop.
// The input has passed SPIR-V validation, including Phi predecessor checks.
inline bool vertex_read_helper(std::span<const std::span<const uint32_t>> body,
                               const auto& literal) {
    using namespace spv;
    using Id = uint32_t;
    std::unordered_set<Id> seen;
    Id block{}, header{}, latch{}, next{}, index{};
    bool closed = false, returned = false;
    auto match = [&](size_t i, Op op, size_t n) {
        return i < body.size() && body[i].size() == n && Op(body[i][0] & 65535) == op;
    };
    for (size_t i = 0; i < body.size(); ++i) {
        const auto a = body[i];
        switch (Op(a[0] & 65535)) {
        case OpLabel:
            block = a[1];
            seen.insert(block);
            break;
        case OpLoopMerge: {
            // Header begins with the counter Phi, optionally followed by
            // accumulator Phis, and ends in an unsigned comparison to four.
            if (header || i < 3 || a.size() != 4 || (a[3] & ~LoopControlDontUnrollMask) ||
                !match(i-1, OpULessThan, 5) || !match(i+1, OpBranchConditional, 4)) return false;
            const auto test = body[i-1], branch = body[i+1];
            if (!literal(test[4], 4) || branch[1] != test[2] || branch[3] != a[1]) return false;
            size_t j = i-1;
            while (j && match(j-1, OpPhi, 7)) --j;
            if (!j || j == i-1 || !match(j-1, OpLabel, 2)) return false;
            const auto phi = body[j];
            if (phi[2] != test[3] || !literal(phi[3], 0) || phi[6] != a[2]) return false;
            header = block;
            latch = a[2];
            index = phi[2];
            next = phi[5];
            break;
        }
        case OpBranchConditional:
            if (seen.contains(a[2]) || seen.contains(a[3])) return false;
            break;
        case OpBranch:
            if (!seen.contains(a[1])) break;
            if (closed || block != latch || a[1] != header || i < 2 ||
                !match(i-2, OpLabel, 2) || !match(i-1, OpIAdd, 5) ||
                body[i-1][2] != next || body[i-1][3] != index || !literal(body[i-1][4], 1))
                return false;
            closed = true;
            break;
        case OpReturnValue: returned = true; break;
        case OpExtInst: if (!pure_vertex_ext(a)) return false; break;
        case OpLoad: if (a.size() != 4) return false; break;
        case OpImageSampleExplicitLod:
            if (a.size() != 7 || a[5] != ImageOperandsLodMask) return false;
            break;
        case OpSampledImage:
        case OpFunctionParameter: case OpSelectionMerge: case OpSelect: case OpPhi:
        case OpVectorExtractDynamic: case OpVectorInsertDynamic: case OpCompositeConstruct:
        case OpCompositeExtract: case OpAccessChain: case OpArrayLength: case OpBitFieldUExtract:
        case OpBitcast: case OpBitwiseAnd: case OpBitwiseOr: case OpConvertUToF: case OpFMul:
        case OpIAdd: case OpIEqual: case OpIMul: case OpINotEqual: case OpISub: case OpLogicalAnd:
        case OpShiftLeftLogical: case OpShiftRightLogical: case OpSLessThan: case OpSNegate:
        case OpULessThan: break;
        default: return false;
        }
    }
    return returned && (!header || closed);
}
}
