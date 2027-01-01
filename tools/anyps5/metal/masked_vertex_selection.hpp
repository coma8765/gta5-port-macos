#pragma once

#include "vertex_read_helpers.hpp"
#include "vertex_vote_facts.hpp"
#include <cstdint>
#include <span>
#include <unordered_map>
#include <unordered_set>

namespace bridge {
// For validated vertex modules with ordinary, immutable reads. When P is true,
// any(P) must enter the body. When P is false, skipping it is equivalent only
// if the body has no effects and every value leaving it equals the bypass value.
// A nested uniform vote already agrees on all active lanes. The enclosing
// exit proof covers its inactive lanes, including both arms of this branch.
inline bool masked_vertex_selection(std::span<const uint32_t> code, uint32_t header,
                                    uint32_t predicate, uint32_t skip,
                                    const std::unordered_set<uint32_t>& helpers,
                                    const VertexVoteFacts& facts, bool uniform, size_t& length) {
    using namespace spv;
    using Id = uint32_t;
    if (code.size() < 7 || code[0] != ((3u << 16) | OpSelectionMerge) ||
        code[3] != ((4u << 16) | OpBranchConditional) || code[4] != skip ||
        code[5] != code[1] || code[6] == code[1]) return false;
    const Id merge = code[1];
    std::unordered_set<Id> pending{code[6]};
    std::unordered_map<Id, Id> inactive;
    auto fallback = [&](Id x) { return inactive.contains(x) ? inactive.at(x) : x; };
    const auto size = code.size();
    Id block{}, exit{};
    bool matched = false;
    code = code.subspan(7);
    while (!code.empty()) {
        const auto n = code.front() >> 16;
        if (!n || n > code.size()) return false;
        const auto a = code.first(n);
        const auto op = Op(a[0] & 65535);
        code = code.subspan(n);
        if (block == merge) {
            // Inspect every Phi in the merge block, even across debug records.
            if (op == OpPhi) {
                if (n != 7 || a[4] != header || a[6] != exit ||
                    (!uniform && fallback(a[5]) != a[3])) return false;
                matched = true;
            }
            if (op == OpBranch || op == OpBranchConditional || op == OpReturn) return matched;
            if (op == OpLabel || op == OpFunctionEnd) return false;
            continue;
        }
        switch (op) {
        case OpLabel:
            if (n != 2) return false;
            block = a[1];
            // Backedges and branches outside the region leave unresolved targets.
            if (block == merge) {
                if (!exit || !pending.empty()) return false;
                length = size - code.size();
            } else if (!pending.erase(block)) return false;
            break;
        case OpBranch:
            if (n != 2) return false;
            if (a[1] == merge) {
                if (exit) return false;
                exit = block;
            } else pending.insert(a[1]);
            break;
        case OpBranchConditional:
            if (n != 4) return false;
            pending.insert(a[2]);
            pending.insert(a[3]);
            break;
        case OpSelect:
            if (n != 6) return false;
            if (facts.implies(a[3], predicate) || fallback(a[4]) == fallback(a[5]))
                inactive[a[2]] = fallback(a[5]);
            break;
        case OpPhi:
            // Both incoming definitions must select the same fallback ID.
            if (n == 7 && fallback(a[3]) == fallback(a[5])) inactive[a[2]] = fallback(a[3]);
            break;
        case OpLoad:
            if (n != 4) return false;
            break;
        case OpFunctionCall:
            if (n < 4 || !helpers.contains(a[3])) return false;
            break;
        case OpExtInst:
            if (!pure_vertex_ext(a)) return false;
            break;
        case OpFDiv: case OpFNegate: case OpSGreaterThan: case OpSLessThan:
        case OpFOrdGreaterThan: case OpFOrdGreaterThanEqual: case OpFOrdLessThan:
        case OpFOrdLessThanEqual: case OpFOrdEqual: case OpFOrdNotEqual:
        case OpFUnordNotEqual: case OpULessThanEqual:
        case OpLogicalNot: case OpShiftLeftLogical: case OpFSub:
        case OpSelectionMerge: case OpAccessChain: case OpArrayLength:
        case OpBitFieldUExtract: case OpBitcast: case OpBitwiseAnd: case OpBitwiseOr:
        case OpBitwiseXor: case OpCompositeConstruct: case OpCompositeExtract:
        case OpCopyObject: case OpFAdd: case OpFMul: case OpIAdd: case OpIEqual:
        case OpIMul: case OpINotEqual: case OpISub: case OpLogicalAnd: case OpLogicalOr:
        case OpShiftRightLogical: case OpUGreaterThan: case OpULessThan:
            break;
        default: return false;
        }
    }
    return false;
}
}
