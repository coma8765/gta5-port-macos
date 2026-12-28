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
// AnyPS5 synthesizes s2 and s3 from the requested subgroup width, so a
// wider target is safe only if those launch values cannot escape as data.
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
    require(literal(s2, (64u << 12) | (64u << 22)) && literal(s3, 64u | (64u << 8)));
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
        if (first->Opcode() == BitwiseAnd32) {
            require(literal(first->Argument(1), 255));
        } else {
            require(first->Opcode() == ShiftRightLogical32);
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
        // ~0ull >> (64 - width) covers exactly the participating width.
        // The mask itself may never escape, even through one of its words.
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
        require(half[0] && half[1]);
        for (unsigned k : {0u, 1u}) for (Value use : half[k]->Uses()) {
            if (use->Opcode() == BitwiseAnd32) {
                // AND with the corresponding ballot word is the identity
                // because no ballot bit outside the width can be set.
                Value bits = use->Argument(1);
                require(use->Argument(0) == half[k] && bits->Opcode() == CompositeExtractU32x4 &&
                        bits->Argument(0)->Opcode() == Ballot && literal(bits->Argument(1), k));
                continue;
            }
            // A participating invocation's own mask bit is always set.
            require(use->Opcode() == SelectU32 && use->Argument(1) == half[0] && use->Argument(2) == half[1]);
            Value cmp = use->Argument(0);
            require(cmp->Opcode() == ULessThan32 && cmp->Argument(0)->Opcode() == LaneId &&
                    literal(cmp->Argument(1), 32));
            Value shifted = only(use, ShiftRightLogical32, 0);
            Value index = shifted->Argument(1);
            Value bit = only(shifted, BitwiseAnd32, 0);
            require(index->Opcode() == BitwiseAnd32 && index->Argument(0) == cmp->Argument(0) &&
                    literal(index->Argument(1), 31) && literal(bit->Argument(1), 1));
        }
    }
}
}
