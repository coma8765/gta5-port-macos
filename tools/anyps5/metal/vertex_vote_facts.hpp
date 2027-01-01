#pragma once
#include "spirv.hpp"
#include "GLSL.std.450.h"
#include <algorithm>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bridge {
// Facts about the tentative, scalarized module. No SPIR-V is committed
// until every vote, including nested votes, has passed its exit proof.
class VertexVoteFacts {
    using Id = uint32_t;
    using Inst = std::span<const Id>;
    std::unordered_map<Id, Id> aliases;
    std::unordered_map<Id, std::pair<Id, Id>> conjunctions;
    std::unordered_set<Id> uniform;
    bool immutable = true;

public:
    Id root(Id x) const { return aliases.contains(x) ? aliases.at(x) : x; }

    // A conjunction implies each of its operands. Stop on unusually deep
    // expressions, rather than allowing unbounded recursion in the importer.
    bool implies(Id x, Id p, unsigned depth = 8) const {
        x = root(x);
        if (x == root(p)) return true;
        if (!depth || !conjunctions.contains(x)) return false;
        const auto [l,r] = conjunctions.at(x);
        return implies(l,p,depth-1) || implies(r,p,depth-1);
    }

    // All participating lanes in the enclosing body have p. For their
    // inner vote to be uniform, lanes outside p must not turn it on when
    // these lanes vote false. A conjunction of p and draw constants suffices.
    bool uniform_inside(Id x, Id p, unsigned depth = 8) const {
        if (!immutable) return false;
        x = root(x);
        if (x == root(p) || uniform.contains(x)) return true;
        if (!depth || !conjunctions.contains(x)) return false;
        const auto [l,r] = conjunctions.at(x);
        return uniform_inside(l,p,depth-1) && uniform_inside(r,p,depth-1);
    }

    explicit VertexVoteFacts(Inst module) {
        using namespace spv;
        std::unordered_set<Id> yes, no, outputs;
        struct Edge { Id from, test, merge; };
        std::unordered_map<Id, std::vector<Edge>> edges;
        Id block{}, merge{};
        auto each = [&](auto visit) {
            for (auto code = module.subspan(5); !code.empty();) {
                auto a = code.first(code.front() >> 16);
                const auto op = Op(a[0] & 65535);
                // The packager validates the module. Keep the standalone
                // translator bounded if an operand is missing.
                unsigned minimum = 1;
                switch (op) {
                case OpLabel: case OpSelectionMerge: case OpBranch: case OpStore:
                    minimum = 2; break;
                case OpConstantTrue: case OpConstantFalse: case OpConstant:
                    minimum = 3; break;
                case OpBranchConditional: case OpVariable: case OpCopyObject:
                    minimum = 4; break;
                case OpExtInst: case OpLogicalAnd: case OpAccessChain:
                case OpShiftRightLogical: case OpIAdd: case OpBitwiseAnd:
                case OpSGreaterThan: case OpULessThan:
                    minimum = 5; break;
                case OpSelect: minimum = 6; break;
                default: break;
                }
                if (a.size() < minimum) throw std::runtime_error("unsupported_vertex_ballot");
                visit(op, a);
                code = code.subspan(a.size());
            }
        };
        each([&](Op op, Inst a) {
            switch (op) {
            case OpLabel: block = a[1]; merge = 0; break;
            case OpSelectionMerge: merge = a[1]; break;
            case OpBranch: edges[a[1]].push_back({block,0,0}); break;
            case OpBranchConditional:
                for (Id target : {a[2],a[3]}) edges[target].push_back({block,a[1],merge});
                break;
            case OpVariable:
                if (a[3] == StorageClassOutput) outputs.insert(a[2]);
                break;
            case OpAccessChain:
                if (outputs.contains(a[3])) outputs.insert(a[2]);
                break;
            case OpStore:
                if (!outputs.contains(a[1])) immutable = false;
                break;
            case OpExtInst:
                if (a[4] == GLSLstd450Modf || a[4] == GLSLstd450Frexp) immutable = false;
                break;
            case OpCopyMemory: case OpCopyMemorySized: case OpImageWrite:
            case OpSwitch: case OpAtomicFlagTestAndSet: case OpAtomicFlagClear:
                immutable = false;
                break;
            default:
                if (op >= OpAtomicLoad && op <= OpAtomicXor) immutable = false;
            }
        });
        // Two disjoint straight-line arms of the same uniform branch.
        // Every intermediate label must have just one predecessor.
        auto arm = [&](Id label) -> Id {
            for (unsigned k = 0; k < 32; ++k) {
                if (!edges.contains(label) || edges.at(label).size() != 1) return 0;
                const auto e = edges.at(label).front();
                if (e.test) return e.merge == block && uniform.contains(e.test) ? e.from : 0;
                label = e.from;
            }
            return 0;
        };
        each([&](Op op, Inst a) {
            auto all = [&](size_t start) {
                return std::ranges::all_of(a.subspan(start), [&](Id id) { return uniform.contains(id); });
            };
            switch (op) {
            case OpLabel: block = a[1]; break;
            case OpConstantTrue: yes.insert(a[2]); uniform.insert(a[2]); break;
            case OpConstantFalse: no.insert(a[2]); uniform.insert(a[2]); break;
            case OpConstant: uniform.insert(a[2]); break;
            case OpVariable:
                if (a[3] == StorageClassPushConstant || a[3] == StorageClassStorageBuffer)
                    uniform.insert(a[2]);
                break;
            case OpAccessChain: case OpShiftRightLogical: case OpIAdd:
            case OpBitwiseAnd: case OpSGreaterThan: case OpULessThan:
                if (all(3)) uniform.insert(a[2]);
                break;
            case OpArrayLength: case OpLoad:
                if (a.size() == (op == OpLoad ? 4 : 5) && uniform.contains(a[3])) uniform.insert(a[2]);
                break;
            case OpPhi:
                if (a.size() == 7 && uniform.contains(a[3]) && uniform.contains(a[5])) {
                    const auto head = arm(a[4]);
                    if (head && head == arm(a[6])) uniform.insert(a[2]);
                }
                break;
            case OpCopyObject: aliases[a[2]] = root(a[3]); break;
            case OpSelect:
                if (!no.contains(a[5])) break;
                [[fallthrough]];
            case OpLogicalAnd: {
                const auto l = root(a[3]), r = root(a[4]);
                if (l == r || yes.contains(r)) aliases[a[2]] = l;
                else if (yes.contains(l)) aliases[a[2]] = r;
                else conjunctions[a[2]] = {l,r};
                break;
            }
            default: break;
            }
        });
    }
};
}
