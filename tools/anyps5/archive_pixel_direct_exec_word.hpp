#pragma once

#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// EXECZ can skip the entire scalar queue. A lane in this arm proves only
// its own vector consumers run. Neither half of VCC may carry a word into
// the complementary arm or out of the restore (forget_writes).
struct PixelDirectExecWord {
    unsigned start{}, target{}, drain{}, owner{}, base{}, end{};

    bool issue(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred,
               ScalarMemory& sm, const PixelStageBuilder& stage, PixelReadChoice& choices,
               std::string& body, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        if (i.op != O::SBufferLoadDword || pred.regions.size() != 1 ||
            pred.activity() != PixelPredicates::Activity::unresolved || sm.pending_words().any() ||
            !sm.direct(i.source0.reg,4)) return false;
        const auto& arm = pred.regions.front();
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        if (arm.alternate || !arm.target || arm.restore == pred.none || arm.local_reload != pred.none ||
            arm.outer_restore || arm.filter_restore || pred.expanding) return false;
        const auto slot = std::ranges::find_if(stage.reads,[&](const Read& r) {
            return r.prefix() && r.sgpr == i.source0.reg;
        });
        if (slot == stage.reads.end()) return false;
        if (start != arm.start || target != arm.target) {
            const auto* edge = at(arm.start+4);
            const auto* join = at(arm.target);
            if (owner || !choices.waiting.empty() || !at(arm.start) ||
                at(arm.start)->op != O::SAndSaveexecB64 || !edge || edge->op != O::SCbranchExecz ||
                edge->branchTarget != arm.target || !join ||
                (join->rawWords[0] != (0xbefe0400u | arm.restore) &&
                 join->rawWords[0] != (0x8afe7e00u | arm.restore))) return false;
            base = i.source0.reg;

            // Prove a straight-line queue from the edge to the join.
            // Between issues allow only independent VGPR conversions.
            unsigned queued = 0;
            unsigned last_wait = 0;
            end = 0;
            for (unsigned pc = arm.start+8; pc < arm.target;) {
                const auto* op = at(pc);
                if (!op || !op->wordCount || !op->unsupportedReason.empty()) return false;
                pc += 4*op->wordCount;
                if (op->op == O::SBufferLoadDword) {
                    if (op->family != F::SMEM || op->wordCount != 2 || op->dataDwordCount != 1 ||
                        op->source0.kind != K::ScalarRegister || op->source0.reg != base ||
                        op->source1.kind != K::Null || op->rawWords[1] >> 25 != 125 ||
                        (op->destination.kind != K::VccLo && op->destination.kind != K::VccHi))
                        return false;
                    const unsigned bit = op->destination.kind == K::VccLo ? 1 : 2;
                    if (queued & bit) return false;
                    queued |= bit;
                    end = std::max(end,op->memoryOffset+4u);
                } else if (op->op == O::SWaitcnt) {
                    if (queued && op->rawWords[0] != 0xbf8cc07fu) return false;
                    if (queued) last_wait = op->programCounter;
                    queued = 0;
                } else if (queued) {
                    if (op->op != O::VCvtU32F32 || op->source0.kind != K::VectorRegister ||
                        op->destination.kind != K::VectorRegister) return false;
                } else if (op->op != O::VMulF32 && op->op != O::VAddF32 && op->op != O::VMaxF32 &&
                           op->op != O::VMovB32 && op->op != O::VCvtU32F32 && op->op != O::VAdd3U32 &&
                           op->op != O::VMinF32 && op->op != O::VCndmaskB32 && op->op != O::VAndB32 &&
                           op->op != O::VCmpNeqF32 && op->op != O::VCmpLtF32 && op->op != O::VCmpNeU32)
                    return false;
            }
            if (queued || !last_wait) return false;

            // A later mandatory issue may extend the same slot. Skip
            // conditional intervals and verify the actual binding at commit.
            if (!std::ranges::any_of(stage.reads,[&](const Read& r) {
                return r.prefix() && r.sgpr == base && r.offset+r.bytes >= end;
            })) {
                unsigned frontier = arm.target;
                for (unsigned pc = arm.target+4; const auto* op = at(pc); pc += 4*op->wordCount) {
                    if (!op->wordCount) break;
                    if (op->family == F::SOPP && op->op != O::SWaitcnt) {
                        if (op->op != O::SCbranchExecz || op->branchTarget <= pc) break;
                        frontier = std::max(frontier,op->branchTarget);
                    }
                    if (pc >= frontier && op->family == F::SMEM && op->opcodeId >= 8 &&
                        op->source0.kind == K::ScalarRegister && op->source0.reg == base &&
                        op->source1.kind == K::Null && op->memoryOffset+4*op->dataDwordCount >= end) {
                        owner = pc;
                        break;
                    }
                }
                if (!owner) return false;
            }
            drain = last_wait;
            start = arm.start;
            target = arm.target;
        }
        if (base != i.source0.reg) return false;
        auto scratch = sm;
        std::vector<Read> reads;
        std::string args;
        const unsigned dst = pred.physical(i.destination);
        scalar_load(scratch,reads,args,i,dst);
        require(reads.front().prefix() && reads.front().sgpr == base && i.programCounter < drain);
        pred.overwrite(dst,require);
        sm.invalidate(dst);
        const auto name = "p" + std::to_string(i.programCounter);
        body += "    uint " + name + " = " + pred.active_lanes() + " ? b" +
                std::to_string(slot->slot) + "[" + std::to_string(i.memoryOffset/4) + "] : 0u;\n";
        choices.waiting.push_back({dst,name});
        return true;
    }

    void commit(unsigned pc, const Read& read, const PixelPredicates& pred, auto require) {
        if (!owner || pc != owner) return;
        require(!pred.guarded() && read.prefix() && read.sgpr == base && read.offset+read.bytes >= end);
        owner = 0;
    }
};
}
