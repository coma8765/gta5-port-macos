#pragma once
#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// EXECZ skips the private quad. The first instruction after restoring
// EXEC must reload the same destinations from the same direct prefix.
struct PixelExecQuad632 {
    unsigned drain{}, owner{}, base{}, slot{}, end{};

    bool issue(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred,
               ScalarMemory& sm, const PixelStageBuilder& stage, PixelReadChoice& choices,
               std::string& body, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        if (owner || i.op != O::SBufferLoadDwordx4 || pred.regions.size() != 1 ||
            pred.activity() != PixelPredicates::Activity::unresolved || pred.expanding ||
            !pred.copies.empty() || !choices.waiting.empty() || sm.pending_words().any()) return false;
        const auto& arm = pred.regions.front();
        const unsigned pc = i.programCounter, src = i.source0.reg, dst = i.destination.reg;
        if (arm.alternate || arm.restore == pred.none || arm.outer_restore || arm.filter_restore ||
            arm.restore_pc || arm.local_reload != pred.none || arm.target <= pc+20 ||
            src%4 || dst%4 || dst > 100 || !sm.direct(src,4) || (dst < src+4 && src < dst+4))
            return false;
        auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
        const auto* save = at(arm.start);
        const auto* edge = at(arm.start+4);
        const auto* join = at(arm.target);
        if (!save || save->op != O::SAndSaveexecB64 || save->source0.kind != K::VccLo ||
            !edge || edge->op != O::SCbranchExecz || edge->branchTarget != arm.target ||
            !join || join->op != O::SMovB64 || join->wordCount != 1 ||
            join->rawWords[0] != (0xbefe0400u | arm.restore)) return false;

        // Only an independent literal/VGPR select may precede LGKM(0).
        const auto* select = at(pc+8);
        const auto* wait = at(pc+16);
        if (!select || select->op != O::VCndmaskB32 || select->wordCount != 2 ||
            select->family != RdnaInstructionFamily::VOP2 ||
            select->source0.kind != K::LiteralConstant || select->source1.kind != K::VectorRegister ||
            !wait || wait->op != O::SWaitcnt || wait->wordCount != 1 ||
            wait->rawWords[0] != 0xbf8cc07fu) return false;

        auto quad = [&](const RdnaInstruction* op) {
            return op && op->op == O::SBufferLoadDwordx4 && op->wordCount == 2 &&
                op->dataDwordCount == 4 && op->destination.kind == K::ScalarRegister &&
                op->source0.kind == K::ScalarRegister && op->source1.kind == K::Null &&
                op->rawWords[0] == (0xf4280000u | dst << 6 | src >> 1) &&
                (op->rawWords[1] & 0xfff00003u) == 0xfa000000u &&
                op->memoryOffset == (op->rawWords[1] & 0xfffffu);
        };
        const auto* reload = at(arm.target+4);
        if (!quad(&i) || !quad(reload) || reload->memoryOffset < i.memoryOffset) return false;
        const auto prior = std::ranges::find_if(stage.reads,[&](const Read& r) {
            return r.prefix() && r.sgpr == src;
        });
        if (prior == stage.reads.end()) return false;

        auto scratch = sm;
        std::vector<Read> reads;
        std::string args;
        scalar_load(scratch,reads,args,i,dst);
        require(reads.front().prefix() && reads.front().sgpr == src);
        drain = pc+16;
        owner = arm.target+4;
        base = src;
        slot = prior->slot;
        end = i.memoryOffset+16;
        for (unsigned n = 0; n < 4; ++n) {
            pred.overwrite(dst+n,require);
            sm.invalidate(dst+n);
            const auto name = "p" + std::to_string(pc) + "_" + std::to_string(n);
            body += "    uint " + name + " = " + pred.active_lanes() + " ? b" +
                    std::to_string(slot) + "[" + std::to_string(i.memoryOffset/4+n) + "] : 0u;\n";
            choices.waiting.push_back({dst+n,name});
        }
        return true;
    }

    void commit(unsigned pc, const Read& r, const PixelPredicates& pred, auto require) {
        if (!owner || owner != pc) return;
        require(!pred.guarded() && r.prefix() && r.sgpr == base && r.slot == slot &&
                r.offset+r.bytes >= end);
        owner = 0;
    }
};
}
