#pragma once
#include "ControlFlow/GraphBuilder.hpp"
#include "ControlFlow/Structurizer.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "Translation/InstructionTranslator.hpp"
#include "Translation/ShaderInputInfoBuilder.hpp"
#include "Translation/EmbeddedVertexFetch.hpp"
#include "Optimization/SsaBuilder.hpp"
#include "Optimization/DeadCodeEliminator.hpp"

namespace {
using namespace ShaderRecompiler;
// Match the indexed vertex front end before any constants have been folded.
// AnyPS5 synthesizes both counts in s3 from the subgroup width. In a
// triangle draw the number of primitives can be smaller than the number
// of vertices. Check the two masks independently on both guest widths.
void check_vertex_launch(const RecompileRequest& req) {
    const auto& cx = req.context;
    const auto decoded = RdnaInstructionDecoder{}.Decode(req.shader.code);
    const SwappcInfo calls{true, cx.userDataBaseRegister, uint32_t(cx.userData.size()),
                           cx.waveSize, cx.linkedCallFallbacks};
    auto cfg = GraphBuilder{}.Build(decoded, &calls);
    Structurizer{}.Structurize(cfg);
    TranslateOptions opts{};
    opts.stage = ShaderStageKind::Vertex;
    opts.shaderHash = req.shader.codeAddress;
    opts.waveSize = cx.waveSize;
    opts.userDataBaseRegister = cx.userDataBaseRegister;
    opts.userDataCount = calls.userDataCount;
    opts.floatMode = cx.floatMode;
    opts.inputInfo = BuildShaderStageInputInfo(opts.stage, cx, req.target.subgroupSize);
    const auto* vertex = opts.inputInfo.vertex;
    EmbeddedFetchPlan fetch;
    if (vertex && vertex->fetchEmbedded) {
        fetch = EmbeddedVertexFetchAnalyzer{}.Analyze(decoded, vertex->fetchAttribReg, vertex->fetchBufferReg,
            opts.userDataBaseRegister, opts.userDataCount, opts.waveSize);
        opts.embeddedFetch = &fetch;
    }
    auto prog = InstructionTranslator{}.Translate(decoded, cfg, opts);
    using enum IrOpcode;
    using Value = const IrValue*;
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_indexed_vertex_launch_state");
    };
    auto literal = [](Value v, uint32_t n) {
        return v && v->Type() == IrType::U32 && v->HasImmediate() && v->ImmediateU32() == n;
    };
    // Keep the actual defining values. The pinned builder makes a distinct
    // leaf for each constant. Subsequent writes to s2/s3 get their own SSA
    // values, including across control flow and multi-register loads.
    Value s2{}, s3{};
    require(!prog.BlockOrder().empty());
    for (Value v : prog.BlockOrder().front()->Instructions()) {
        if (v->Opcode() != SetScalarRegister) continue;
        const auto reg = v->Argument(0)->Register().index;
        if (reg == 2) { require(!s2); s2 = v->Argument(1); }
        if (reg == 3) { require(!s3); s3 = v->Argument(1); }
    }
    const auto lanes = cx.waveSize;
    require((lanes == 32 || lanes == 64) && req.target.subgroupSize == lanes &&
            prog.Resources().stage == IrShaderStage::Vertex &&
            literal(s2, (lanes << 12) | (lanes << 22)) && literal(s3, lanes | (lanes << 8)));
    SsaBuilder{}.Rewrite(prog);
    DeadCodeEliminator d;
    d.RemoveIdentities(prog);
    d.Eliminate(prog);
    require(!s2->HasUses());

    auto only = [&](Value v, IrOpcode op, unsigned operand) -> Value {
        require(v->UseCount() == 1);
        Value user = *v->Uses().begin();
        require(user->Opcode() == op && user->Argument(operand) == v);
        return user;
    };
    for (Value first : s3->Uses()) {
        // Only the two unsigned count bytes may reach EXEC. Check the
        // pinned translator's scalar BFE expansion before constant folding.
        Value count = first;
        require(first->Argument(0) == s3);
        const bool primitive = first->Opcode() == ShiftRightLogical32;
        if (!primitive) {
            require(first->Opcode() == BitwiseAnd32);
            require(literal(first->Argument(1), 255));
        } else {
            auto field = [&](Value v, unsigned offset, unsigned bits) {
                return v->Opcode() == BitFieldUExtract && literal(v->Argument(0), 0x80008) &&
                       literal(v->Argument(1), offset) && literal(v->Argument(2), bits);
            };
            require(field(first->Argument(1), 0, 5));
            Value left = only(first, ShiftLeftLogical32, 0);
            Value right = only(left, ShiftRightLogical32, 0);
            Value shift = left->Argument(1);
            require(right->Argument(1) == shift && shift->Opcode() == BitwiseAnd32 &&
                    literal(shift->Argument(1), 31));
            Value sub = shift->Argument(0);
            require(sub->Opcode() == ISub32 && literal(sub->Argument(0), 32));
            Value width = sub->Argument(1);
            require(width->Opcode() == UMin32 && literal(width->Argument(1), 32) &&
                    field(width->Argument(0), 16, 7));
            count = only(right, SelectU32, 1);
            Value valid = count->Argument(0);
            require(valid->Opcode() == INotEqual32 && valid->Argument(0) == width &&
                    literal(valid->Argument(1), 0) && literal(count->Argument(2), 0));
        }
        // ~0ull >> (64 - count). Neither the count nor the raw mask may escape.
        Value distance = only(count, ISub32, 1);
        Value mask = only(distance, ShiftRightLogical64, 1);
        Value ones = mask->Argument(0);
        require(literal(distance->Argument(0), 64) && ones->Opcode() == CompositeConstructU64 &&
                literal(ones->Argument(0), UINT32_MAX) && literal(ones->Argument(1), UINT32_MAX));
        Value half[2]{};
        for (Value word : mask->Uses()) {
            require(word->Opcode() == CompositeExtractU64 && word->Argument(0) == mask);
            const unsigned k = literal(word->Argument(1), 0) ? 0 : 1;
            require(literal(word->Argument(1), k) && !half[k]);
            half[k] = word;
        }
        const unsigned words = lanes / 32;
        require(half[0] && bool(half[1]) == (words == 2));
        auto ballot_word = [&](Value v, unsigned k) {
            return v->Opcode() == CompositeExtractU32x4 && v->Argument(0)->Opcode() == Ballot &&
                   literal(v->Argument(1), k);
        };
        auto inverse_word = [&](Value v, unsigned k) {
            if (v->Opcode() != BitwiseAnd32 || v->Argument(0) != half[k]) return false;
            Value rhs = v->Argument(1);
            return rhs->Opcode() == BitwiseNot32 && ballot_word(rhs->Argument(0), k);
        };
        // Match TranslationContext::threadBit. A complemented ballot can
        // set bits for inactive lanes. Only the participating lane's own
        // bit is equivalent when the vertex count is synthesized.
        auto lane_bit = [&](Value use, Value word, unsigned k, bool inverse) {
            Value shifted = use;
            if (words == 2) {
                require(use->Opcode() == SelectU32 && use->Argument(1+k) == word);
                Value other = use->Argument(2-k);
                require(inverse ? inverse_word(other, 1-k) : other == half[1-k]);
                shifted = only(use, ShiftRightLogical32, 0);
            } else {
                require(use->Opcode() == ShiftRightLogical32 && use->Argument(0) == word);
            }
            Value index = shifted->Argument(1);
            Value bit = only(shifted, BitwiseAnd32, 0);
            require(index->Opcode() == BitwiseAnd32 && index->Argument(0)->Opcode() == LaneId &&
                    literal(index->Argument(1), 31) && literal(bit->Argument(1), 1));
            if (words == 2) {
                Value cmp = use->Argument(0);
                require(cmp->Opcode() == ULessThan32 && cmp->Argument(0) == index->Argument(0) &&
                        literal(cmp->Argument(1), 32));
            }
            return bit;
        };
        for (unsigned k = 0; k < words; ++k) for (Value use : half[k]->Uses()) {
            if (use->Opcode() == BitwiseAnd32) {
                // Only the vertex mask covers every participating vertex.
                require(!primitive && use->Argument(0) == half[k]);
                if (ballot_word(use->Argument(1), k)) continue;
                require(inverse_word(use, k));
                for (Value next : use->Uses()) {
                    // A fresh positive ballot clears all inactive lanes.
                    if (next->Opcode() == BitwiseAnd32) {
                        require(next->Argument(0) == use && ballot_word(next->Argument(1), k));
                    } else {
                        Value pred = only(lane_bit(next, use, k, true), INotEqual32, 0);
                        require(literal(pred->Argument(1), 0));
                    }
                }
                continue;
            }
            if (primitive) require(half[k]->UseCount() == 1);
            Value bit = lane_bit(use, half[k], k, false);
            if (primitive) {
                // The high byte can only guard a primitive export. The
                // pinned EmitSetAttribute stores that target in mesh stages
                // only. A vertex write under this predicate is observable.
                Value pred = only(bit, INotEqual32, 0);
                require(literal(pred->Argument(1), 0));
                Value output = only(pred, SetAttribute, 1);
                const auto i = output->Flags<ExportFlags>().index;
                const auto& exports = prog.Metadata().exportInfo;
                require(i < exports.size() && exports[i].kind == ExportTargetKind::Primitive &&
                        exports[i].target == 0x14);
            }
        }
    }
}
}
