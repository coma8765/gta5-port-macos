#pragma once

#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// The scalar branches already captured their predicates. Reuse only a
// mandatory direct prefix, without selecting a draw-time branch or
// extending the binding plan. VCC_LO is data for one lane-local add.
struct PixelMultiVoteWord {
    unsigned after_add{}, end{};

    bool issue(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred,
               ScalarMemory& sm, const PixelStageBuilder& stage, PixelReadChoice& choices,
               std::string& body, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        if (end || pred.regions.size() != 3 || pred.activity() != PixelPredicates::Activity::unresolved ||
            !PixelReadChoice::direct(&i) || i.destination.kind != K::VccLo ||
            i.source1.kind != K::Null || !sm.direct(i.source0.reg,4) ||
            !choices.waiting.empty() || sm.pending_words().any()) return false;

        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const auto& arms = pred.regions;
        const O branches[]{O::SCbranchVccz,O::SCbranchScc0,O::SCbranchScc1};
        for (unsigned n = 0; n < 3; ++n) {
            const auto& arm = arms[n];
            const auto* edge = at(arm.start);
            if (arm.restore != pred.none || arm.alternate || !edge || edge->op != branches[n] ||
                edge->wordCount != 1 || edge->branchTarget != arm.target ||
                !arm.target || arm.condition.empty()) return false;
        }
        // Follow the copied pair back to the zero test. Only independent
        // vector work, a VM drain and an EXEC snapshot may intervene.
        // The branch emitter separately checked uniformity at VCCZ.
        const auto* one = at(arms[1].start-4);
        const auto* two = at(arms[2].start-4);
        auto test = [](const RdnaInstruction* cmp, unsigned value) {
            return cmp && cmp->op == O::SCmpLgU32 && cmp->wordCount == 1 &&
                   cmp->source0.kind == K::IntegerInlineConstant && cmp->source0.value == value &&
                   cmp->source1.kind == K::ScalarRegister && cmp->source1.reg < 106;
        };
        if (!test(one,1) || !test(two,2) || one->source1.reg != two->source1.reg ||
            !pred.literals[one->source1.reg].empty()) return false;
        const unsigned reg = one->source1.reg;
        auto previous = [&](unsigned pc, O skip) {
            const auto* prev = pc >= 4 ? at(pc-4) : nullptr;
            if (prev && prev->op == skip && pc >= 8) prev = at(pc-8);
            return prev;
        };
        const auto* copy = previous(arms[0].start,O::VMulF32);
        if (copy && copy->op == O::SWaitcnt && copy->programCounter >= 4)
            copy = at(copy->programCounter-4);
        if (!copy || copy->op != O::SMovB64 || copy->destination.kind != K::VccLo ||
            copy->source0.kind != K::ScalarRegister || copy->programCounter < 4) return false;
        const auto* select = at(copy->programCounter-4);
        if (select && select->op == O::SMovB64 && select->source0.kind == K::ExecLo &&
            select->destination.kind == K::ScalarRegister &&
            select->destination.reg != copy->source0.reg && select->programCounter >= 4)
            select = at(select->programCounter-4);
        if (!select || select->op != O::SCselectB64 || select->destination.kind != K::ScalarRegister ||
            select->destination.reg != copy->source0.reg || select->source0.kind != K::ExecLo ||
            select->source1.kind != K::IntegerInlineConstant || select->source1.value) return false;
        const auto* zero = previous(select->programCounter,O::VCvtI32F32);
        if (!test(zero,0) || zero->source1.reg != reg || arms[1].start != arms[0].start+8)
            return false;
        for (unsigned pc = arms[1].start+4; pc < two->programCounter; pc += 4) {
            const auto* move = at(pc);
            if (!move || move->op != O::VMovB32 || move->wordCount != 1) return false;
        }
        if (i.programCounter != arms[2].start+4) {
            const auto* clamp = at(arms[2].start+4);
            if (!clamp || clamp->op != O::VMaxF32 ||
                clamp->programCounter+4*clamp->wordCount != i.programCounter) return false;
        }
        const auto selector = sm.value(reg);
        if (selector.terms.size() != 1) return false;
        const auto [op,index,word] = selector.terms.front();
        if (op != ScalarOffset::loaded || word || index >= stage.reads.size()) return false;
        const auto& owner = stage.reads[index];
        if (!owner.prefix() || owner.bytes != 8 || owner.sgpr != i.source0.reg ||
            uint64_t(owner.offset)+owner.bytes < uint64_t(i.memoryOffset)+4) return false;

        const auto* wait = at(i.programCounter+8);
        const auto* add = at(i.programCounter+12);
        if (!wait || wait->op != O::SWaitcnt || wait->wordCount != 1 ||
            wait->rawWords[0] != 0xbf8cc07fu || !add || add->op != O::VAddF32 ||
            add->family != RdnaInstructionFamily::VOP2 || add->wordCount != 2 ||
            add->destination.kind != K::VectorRegister || add->source1.kind != K::VccLo ||
            add->rawWords[0] != (0x0600d4f9u | (add->destination.reg << 17)) ||
            add->rawWords[1] != 0x868606f3u || add->programCounter+8 > arms.back().target)
            return false;

        choices.covered(i,pred.active_lanes(),nullptr,pred,sm,stage,body,require);
        after_add = add->programCounter+8;
        end = arms.back().target;
        return true;
    }

    void check(const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        if (!end || i.programCounter < after_add) return;
        if (i.programCounter == after_add) pred.literals[106].clear();
        if (i.programCounter == end) {
            end = 0;
            return;
        }
        // An indexed view needs independent proof of its full range and
        // format. The scalar prefix alone proves neither. Keep the tail
        // limited to the pure index arithmetic up to the innermost join.
        if (i.op == O::TbufferLoadFormatXyz)
            throw std::runtime_error("unproven conditional typed buffer view at byte " +
                                     std::to_string(i.programCounter));
        require(i.destination.kind == RdnaOperandKind::VectorRegister &&
                (i.op == O::VMulF32 || i.op == O::VRndneF32 ||
                 i.op == O::VCvtI32F32 || i.op == O::VAddNcU32));
    }
};
}
