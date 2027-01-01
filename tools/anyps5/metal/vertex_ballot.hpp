#pragma once

#include "masked_vertex_selection.hpp"
#include <cstring>
#include <stdexcept>
#include <vector>

namespace bridge {
// Work on validated vertex modules before SPIRV-Cross chooses the stage
// ABI. A ballot records the current invocation's predicate at its own bit.
// Both words must be present, even on a host with 32-wide SIMD groups.
inline void lower_vertex_ballots(std::vector<uint32_t>& words) {
    using namespace spv;
    using Id = uint32_t;
    using Inst = std::span<const Id>;
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_vertex_ballot");
    };
    require(words.size() >= 5 && words[0] == MagicNumber && words[1] <= 0x00010300);
    Inst module(words);
    auto walk = [&](auto visit) {
        for (auto tail = module.subspan(5); !tail.empty();) {
            const auto n = tail.front() >> 16;
            require(n && n <= tail.size());
            visit(Op(tail.front() & 65535), tail.first(n));
            tail = tail.subspan(n);
        }
    };
    // The indexed compiler targets SPIR-V 1.3. Its last core instructions
    // are the non-uniform group operations. Exclude extensions and all
    // other collectives, including shuffles in shaders without ballots.
    bool ballot = false;
    Id lane{};
    walk([&](Op op, Inst a) {
        require(op != OpControlBarrier && op != OpMemoryBarrier &&
                (op < OpGroupAsyncCopy || op > OpGroupSMax) &&
                (op < OpGroupNonUniformElect || op == OpGroupNonUniformBallot));
        if (op == OpExtInstImport)
            require(a.size() == 6 && !std::memcmp(a.data()+2, "GLSL.std.450", 13));
        ballot |= op == OpGroupNonUniformBallot;
        if (op != OpDecorate && op != OpMemberDecorate) return;
        const unsigned k = op == OpDecorate ? 2 : 3;
        if (a.size() != k+2 || a[k] != DecorationBuiltIn) return;
        const Id builtin = a[k+1];
        if (builtin == BuiltInSubgroupLocalInvocationId) {
            require(op == OpDecorate && !lane);
            lane = a[1];
        } else {
            require((builtin < BuiltInSubgroupSize || builtin > BuiltInSubgroupId) &&
                    (builtin < BuiltInSubgroupEqMask || builtin > BuiltInSubgroupLtMask));
        }
    });
    if (!ballot) return;

    Id u{}, boolean{}, entry{};
    std::unordered_map<Id, Id> constants;
    std::unordered_map<Id, unsigned> references;
    std::vector<Inst> code;
    walk([&](Op op, Inst a) {
        if (op == OpEntryPoint) {
            require(!entry && a.size() >= 4 && a[1] == ExecutionModelVertex);
            entry = a[2];
        }
        if (op == OpMemoryModel) require(a.size() == 3 && a[1] == AddressingModelLogical);
        if (op == OpTypeBool && a.size() == 2) boolean = a[1];
        if (op == OpTypeInt && a.size() == 4 && a[2] == 32 && !a[3]) u = a[1];
        if (op == OpConstant && a.size() == 4 && a[1] == u) constants[a[2]] = a[3];
        if (op == OpDecorate || op == OpMemberDecorate) {
            const unsigned k = op == OpDecorate ? 2 : 3;
            require(a.size() > k && a[k] != DecorationVolatile && a[k] != DecorationCoherent &&
                    a[k] != DecorationRelaxedPrecision);
        }
        if (op == OpFunction || !code.empty()) {
            code.push_back(a);
            // Include the definition itself. Literal collisions conservatively
            // decline the rewrite. This also catches uses on Phi backedges.
            for (Id arg : a.subspan(1)) ++references[arg];
        } else if (op == OpName || op == OpDecorate || op == OpDecorateId || op == OpGroupDecorate) {
            require(a.size() >= 2);
            for (Id arg : a.subspan(1, op == OpGroupDecorate ? a.size()-1 : 1)) ++references[arg];
        }
    });
    require(entry && u && lane && !code.empty());
    auto literal = [&](Id id, Id n) { return constants.contains(id) && constants.at(id) == n; };
    auto match = [&](size_t i, Op op, unsigned n) {
        return i < code.size() && code[i][0] == ((n << 16) | op);
    };
    std::unordered_set<Id> helpers;
    for (size_t i = 0; i < code.size(); ++i) {
        if (!match(i, OpFunction, 5) || code[i][2] == entry) continue;
        const auto id = code[i][2];
        const size_t begin = ++i;
        while (i < code.size() && !match(i, OpFunctionEnd, 1)) ++i;
        if (i < code.size() && vertex_read_helper(std::span(code).subspan(begin, i-begin), literal))
            helpers.insert(id);
    }
    // Consume a whole pattern only if none of its intermediates escape.
    // Preserve the final boolean's ID and every downstream use.
    const size_t start = code.front().data() - module.data();
    std::vector<Id> out(module.begin(), module.begin()+start);
    out.reserve(module.size());
    auto copy = [&](Inst result, Id pred) {
        out.insert(out.end(), {(4u << 16) | OpCopyObject, result[1], result[2], pred});
    };
    struct Mask { Id high, predicate; };
    std::unordered_map<Id, Mask> masks;
    // Account for the definition and every consumer of each removed word.
    // A pair may feed multiple own-bit reads and further pair intersections.
    std::unordered_map<Id, unsigned> accounted;
    auto remember = [&](Id low, Id high, Id pred) {
        masks.emplace(low, Mask{high, pred});
        accounted[low] = accounted[high] = 1;
    };
    auto consume = [&](Id low, Id high) {
        require(masks.contains(low) && masks.at(low).high == high);
        ++accounted[low];
        ++accounted[high];
        return masks.at(low).predicate;
    };
    auto intersect = [&](Inst low, Inst high, Id left, Id right) {
        require(boolean && low[1] == u && high[1] == u);
        // The low word's original ID is free once its uses are proved.
        out.insert(out.end(), {(5u << 16) | OpLogicalAnd, boolean, low[2], left, right});
        remember(low[2], high[2], low[2]);
    };
    Id block{};
    for (size_t i = 0; i < code.size();) {
        const auto* a = code.data()+i;
        if (match(i, OpLabel, 2)) block = a[0][1];
        if (Op(a[0][0] & 65535) == OpGroupNonUniformBallot) {
            require(match(i, OpGroupNonUniformBallot, 5) && literal(a[0][3], ScopeSubgroup) &&
                    references[a[0][2]] == 3);
            auto extract = [&](size_t n, Id k) {
                require(match(i+n, OpCompositeExtract, 5) && a[n][1] == u &&
                        a[n][3] == a[0][2] && a[n][4] == k);
            };
            extract(1, 0);
            if (match(i+2, OpBitwiseAnd, 5)) {
                // The compiler may intersect each word immediately after extraction.
                extract(3, 1);
                require(match(i+4, OpBitwiseAnd, 5) && a[2][4] == a[1][2] && a[4][4] == a[3][2] &&
                        references[a[1][2]] == 2 && references[a[3][2]] == 2);
                intersect(a[2], a[4], consume(a[2][3], a[4][3]), a[0][4]);
                i += 5;
                continue;
            }
            extract(2, 1);
            if (match(i+3, OpBitwiseOr, 5) && a[3][3] == a[1][2] && a[3][4] == a[2][2]) {
                require(references[a[1][2]] == 2 && references[a[2][2]] == 2);
                // !any(!!P) may skip a pure region whose results for !P
                // are precisely the bypass values. No other vote use is safe.
                require(i >= 2 && match(i-2, OpLogicalNot, 4) && match(i-1, OpLogicalNot, 4) &&
                        a[-1][3] == a[-2][2] && a[0][4] == a[-1][2] &&
                        match(i+4, OpINotEqual, 5) && a[4][3] == a[3][2] && literal(a[4][4], 0) &&
                        match(i+5, OpLogicalNot, 4) && a[5][3] == a[4][2] &&
                        references[a[3][2]] == 2 && references[a[4][2]] == 2 && references[a[5][2]] == 2 &&
                        match(i+6, OpSelectionMerge, 3) &&
                        masked_vertex_selection(module.subspan(a[6].data()-module.data()), block,
                                                a[-2][3], a[5][2], helpers));
                copy(a[4], a[0][4]);
                i += 5;
            } else {
                remember(a[1][2], a[2][2], a[0][4]);
                i += 3;
            }
        } else if (match(i, OpNot, 4) && masks.contains(a[0][3])) {
            // Complementing both words inverts this invocation's bit.
            // Keep the pair tracked so neither integer can escape.
            require(boolean && a[0][1] == u && match(i+1, OpNot, 4) && a[1][1] == u);
            const Id pred = consume(a[0][3], a[1][3]);
            out.insert(out.end(), {(4u << 16) | OpLogicalNot, boolean, a[0][2], pred});
            remember(a[0][2], a[1][2], a[0][2]);
            i += 2;
        } else if (match(i, OpSelect, 6) && masks.contains(a[0][4])) {
            // Selecting a mask or zero gates its own bit by this lane's condition.
            require(match(i+1, OpSelect, 6) && a[0][3] == a[1][3] &&
                    literal(a[0][5], 0) && literal(a[1][5], 0));
            intersect(a[0], a[1], a[0][3], consume(a[0][4], a[1][4]));
            i += 2;
        } else if (match(i, OpBitwiseAnd, 5) && masks.contains(a[0][3])) {
            require(match(i+1, OpBitwiseAnd, 5));
            const Id left = consume(a[0][3], a[1][3]);
            const Id right = consume(a[0][4], a[1][4]);
            intersect(a[0], a[1], left, right);
            i += 2;
        } else if (match(i, OpLoad, 4) && a[0][3] == lane) {
            // ((lane < 32 ? low : high) >> (lane & 31)) & 1
            require(a[0][1] == u && match(i+1, OpULessThan, 5) && a[1][3] == a[0][2] &&
                    literal(a[1][4], 32) && match(i+2, OpSelect, 6) && a[2][3] == a[1][2] &&
                    masks.contains(a[2][4]) && masks.at(a[2][4]).high == a[2][5] &&
                    match(i+3, OpBitwiseAnd, 5) && a[3][3] == a[0][2] && literal(a[3][4], 31) &&
                    match(i+4, OpShiftRightLogical, 5) && a[4][3] == a[2][2] && a[4][4] == a[3][2] &&
                    match(i+5, OpBitwiseAnd, 5) && a[5][3] == a[4][2] && literal(a[5][4], 1) &&
                    match(i+6, OpINotEqual, 5) && a[6][3] == a[5][2] && literal(a[6][4], 0));
            for (unsigned k = 0; k < 6; ++k) require(references[a[k][2]] == (k ? 2 : 3));
            copy(a[6], consume(a[2][4], a[2][5]));
            i += 7;
        } else {
            out.insert(out.end(), a[0].begin(), a[0].end());
            ++i;
        }
    }
    for (auto [id, count] : accounted) require(count > 1 && references[id] == count);
    words.swap(out);
}
}
