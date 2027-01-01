#pragma once

#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// A restored, nonempty EXEC is partitioned by SAVEEXEC and ANDN2.
// At least one successor load runs. Only the intersection of their
// direct binding prefixes is mandatory, even when both masks can vary.
struct PixelDirectExec112 {
    unsigned first{}, second{};

    bool issue(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred,
               ScalarMemory& sm, PixelStageBuilder& stage, PixelReadChoice& choices,
               std::string& body, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        const unsigned pc = i.programCounter, base = i.source0.reg;
        if (!PixelReadChoice::direct(&i) || i.destination.kind != K::VccLo ||
            i.source1.kind != K::Null || !sm.direct(base,4) || sm.pending_words().any() ||
            pred.regions.size() != 1 || pred.activity() != PixelPredicates::Activity::unresolved ||
            pred.expanding || !choices.waiting.empty()) return false;
        const auto& arm = pred.regions.front();
        if (arm.restore == pred.none || arm.local_reload != pred.none || arm.outer_restore ||
            arm.filter_restore || arm.restore_pc || arm.start+8 != pc) return false;

        auto covered = [&](const Read& r) {
            return r.prefix() && r.sgpr == base && r.offset+r.bytes >= uint64_t(i.memoryOffset)+4;
        };
        if (pc == first || pc == second) {
            if (arm.alternate != (pc == second) || !std::ranges::any_of(stage.reads,covered))
                return false;
        } else {
            auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
            auto one = [&](unsigned p, O op) {
                const auto* ins = at(p);
                return ins && ins->wordCount == 1 && ins->unsupportedReason.empty() && ins->op == op;
            };
            auto edge = [&](unsigned p, unsigned target) {
                return one(p,O::SCbranchExecz) && at(p)->branchTarget == target;
            };
            auto wait = [&](unsigned p) {
                return one(p,O::SWaitcnt) && at(p)->rawWords[0] == 0xbf8cc07fu;
            };
            const unsigned join = arm.target;
            if (arm.alternate || !one(arm.start,O::SAndSaveexecB64) || !edge(pc-4,join) ||
                !wait(pc+8) || join <= pc+12 || !one(join,O::SMovB64) ||
                at(join)->rawWords[0] != (0xbefe0400u | arm.restore)) return false;
            // No scalar observation or intervening mask/descriptor change.
            for (unsigned p = pc+12; p < join;) {
                const auto* v = at(p);
                if (!v || !v->wordCount || !v->unsupportedReason.empty() ||
                    v->destination.kind != K::VectorRegister ||
                    (v->op != O::VAddF32 && v->op != O::VMaxF32 && v->op != O::VMovB32))
                    return false;
                p += 4*v->wordCount;
            }
            if (!one(join+4,O::VCmpGtF32) || at(join+4)->destination.kind != K::VccLo ||
                !one(join+8,O::SAndSaveexecB64) || at(join+8)->source0.kind != K::VccLo ||
                !pred.pair(at(join+8)->destination)) return false;
            const unsigned pair = pred.physical(at(join+8)->destination);
            if (pair == 106 || (pair < base+4 && pair+2 > base) ||
                !edge(join+12,join+32) || !one(join+32,O::SAndn2B64) ||
                at(join+32)->rawWords[0] != (0x8afe7e00u | pair) ||
                !edge(join+36,join+56) || !one(join+56,O::SMovB64) ||
                at(join+56)->rawWords[0] != (0xbefe0400u | pair)) return false;

            const auto slot = std::ranges::find_if(stage.reads,[&](const Read& r) {
                return r.prefix() && r.sgpr == base;
            });
            if (slot == stage.reads.end()) return false;
            // Validate both possible issues independently. The binding
            // witness never advances the real scalar queue or defines VCC.
            unsigned common = ~0u;
            for (unsigned p : {join+16,join+40}) {
                const auto* word = at(p);
                if (!PixelReadChoice::direct(word) || word->destination.kind != K::VccLo ||
                    word->source0.reg != base || word->source1.kind != K::Null || !wait(p+8) ||
                    !one(p+12,O::VMovB32) || at(p+12)->source0.kind != K::VccLo ||
                    at(p+12)->destination.kind != K::VectorRegister) return false;
                auto scratch = sm;
                std::vector<Read> reads;
                std::string args;
                scalar_load(scratch,reads,args,*word,106);
                common = std::min(common,reads.front().offset);
            }
            if (common < i.memoryOffset) return false;
            if (!std::ranges::any_of(stage.reads,[&](const Read& r) {
                return r.prefix() && r.sgpr == base && r.offset+r.bytes >= common+4;
            })) {
                Read witness{base,common,4};
                witness.slot = slot->slot;
                stage.reads.push_back(witness);
            }
            first = join+16;
            second = join+40;
        }
        choices.covered(i,pred.active_lanes(),nullptr,pred,sm,stage,body,require);
        return true;
    }
};
}
