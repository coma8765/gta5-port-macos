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

    Id u{}, entry{};
    std::unordered_map<Id, Id> constants;
    std::unordered_map<Id, unsigned> references;
    std::vector<Inst> code;
    walk([&](Op op, Inst a) {
        if (op == OpEntryPoint) {
            require(!entry && a.size() >= 4 && a[1] == ExecutionModelVertex);
            entry = a[2];
        }
        if (op == OpMemoryModel) require(a.size() == 3 && a[1] == AddressingModelLogical);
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
    Id block{};
    for (size_t i = 0; i < code.size();) {
        const auto* a = code.data()+i;
        if (match(i, OpLabel, 2)) block = a[0][1];
        if (Op(a[0][0] & 65535) == OpGroupNonUniformBallot) {
            require(match(i, OpGroupNonUniformBallot, 5) && literal(a[0][3], ScopeSubgroup) &&
                    references[a[0][2]] == 3);
            for (Id k : {0u, 1u}) {
                require(match(i+1+k, OpCompositeExtract, 5) && a[1+k][1] == u &&
                        a[1+k][3] == a[0][2] && a[1+k][4] == k && references[a[1+k][2]] == 2);
            }
            if (match(i+3, OpBitwiseOr, 5) && a[3][3] == a[1][2] && a[3][4] == a[2][2]) {
                // !any(!!P) may skip a pure region whose results for !P
                // are precisely the bypass values. No other vote use is safe.
                require(i >= 2 && match(i-2, OpLogicalNot, 4) && match(i-1, OpLogicalNot, 4) &&
                        a[-1][3] == a[-2][2] && a[0][4] == a[-1][2] &&
                        match(i+4, OpINotEqual, 5) && a[4][3] == a[3][2] && literal(a[4][4], 0) &&
                        match(i+5, OpLogicalNot, 4) && a[5][3] == a[4][2] &&
                        references[a[3][2]] == 2 && references[a[4][2]] == 2 && references[a[5][2]] == 2 &&
                        match(i+6, OpSelectionMerge, 3) &&
                        masked_vertex_selection(module.subspan(a[6].data()-module.data()), block,
                                                a[-2][3], a[5][2]));
                copy(a[4], a[0][4]);
                i += 5;
            } else {
                masks.emplace(a[1][2], Mask{a[2][2], a[0][4]});
                i += 3;
            }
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
            copy(a[6], masks.at(a[2][4]).predicate);
            masks.erase(a[2][4]);
            i += 7;
        } else {
            out.insert(out.end(), a[0].begin(), a[0].end());
            ++i;
        }
    }
    require(masks.empty());
    words.swap(out);
}
}
