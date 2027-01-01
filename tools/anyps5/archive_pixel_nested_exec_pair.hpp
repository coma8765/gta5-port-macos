#pragma once

#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// Neither EXECZ is a lane test. Only the vector copies observe these
// pairs, and both arms drain before leaving. Defer the buffer alias until
// the ordinary, unconditional scalar path has actually bound its prefix.
struct PixelNestedExecPair {
    unsigned owner{}, base{}, end{};

    bool issue(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred,
               ScalarMemory& sm, PixelReadChoice& choices, std::string& body, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        if (pred.regions.size() != 2 || pred.activity() != PixelPredicates::Activity::unresolved ||
            i.op != O::SBufferLoadDwordx2 || i.family != RdnaInstructionFamily::SMEM ||
            i.destination.kind != K::VccLo ||
            i.wordCount != 2 || i.dataDwordCount != 2 || i.source1.kind != K::Null ||
            i.source0.kind != K::ScalarRegister || !sm.direct(i.source0.reg,4) ||
            (i.rawWords[1] >> 25) != 125) return false;

        const auto& outer = pred.regions.front();
        const auto& inner = pred.regions.back();
        const unsigned pc = i.programCounter;
        auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
        auto is = [&](unsigned p, O op) {
            const auto* ins = at(p);
            return ins && ins->op == op && ins->wordCount == 1 && ins->unsupportedReason.empty();
        };
        // Both saves precede the complementary arms. Even on a bypass
        // the inner save must feed ANDN2 and the two restores must use
        // distinct, intact pairs. The predicate stack protects live saves.
        const unsigned save = outer.start+8, flip = save+40, restore = flip+40;
        auto edge = [&](unsigned p, unsigned target) {
            return is(p,O::SCbranchExecz) && at(p)->branchTarget == target;
        };
        auto restores = [&](unsigned p, unsigned reg) {
            return is(p,O::SMovB64) && at(p)->rawWords[0] == (0xbefe0400u | reg);
        };
        if (outer.alternate || outer.target <= restore || outer.restore == inner.restore ||
            inner.start != (inner.alternate ? flip : save) || inner.start+12 != pc ||
            inner.target != pc+28 || !is(outer.start,O::SAndSaveexecB64) ||
            !is(save,O::SAndSaveexecB64) || !is(flip,O::SAndn2B64) ||
            !edge(outer.start+4,outer.target) || !edge(save+4,flip) || !edge(flip+4,restore) ||
            !restores(restore,inner.restore) || !restores(outer.target,outer.restore) ||
            !is(pc-4,O::VMovB32) || !is(pc+8,O::SWaitcnt) ||
            (at(pc+8)->rawWords[0] & 0x3f00u)) return false;
        for (unsigned p = pc+12; p < inner.target; p += 4)
            if (!is(p,O::VMovB32)) return false;
        if (at(pc+12)->source0.kind != K::VccHi || at(pc+16)->source0.kind != K::VccLo)
            return false;

        auto scratch = sm;
        std::vector<Read> reads;
        std::string args;
        scalar_load(scratch,reads,args,i,106);
        const auto& pair = reads.front();
        const unsigned limit = pair.offset + pair.bytes;
        // Look ahead only to avoid changing the first stop on short
        // prefixes. commit() checks the actual reaching definition and slot.
        unsigned candidate = 0;
        for (unsigned p = outer.target+4; const auto* next = at(p); p += 4*next->wordCount) {
            if (!next->wordCount || (next->family == RdnaInstructionFamily::SOPP &&
                                     next->op != O::SWaitcnt)) break;
            if (PixelReadChoice::direct(next) && next->source0.reg == pair.sgpr &&
                next->memoryOffset >= limit-4) {
                candidate = p;
                break;
            }
        }
        if (!candidate || (owner && (owner != candidate || base != pair.sgpr))) return false;
        owner = candidate;
        base = pair.sgpr;
        end = std::max(end,limit);
        for (unsigned n : {0u,1u}) {
            pred.overwrite(106+n,require);
            sm.invalidate(106+n);
            const auto name = "p" + std::to_string(pc) + "_" + std::to_string(n);
            body += "    uint " + name + " = (" + pred.active_lanes() + ") ? nested" +
                    std::to_string(owner) + "[" + std::to_string(pair.offset/4+n) + "] : 0u;\n";
            choices.waiting.push_back({106+n,name});
        }
        return true;
    }

    void commit(unsigned pc, const Read& read, const PixelPredicates& pred,
                std::string& body, auto require) {
        if (!owner || pc != owner) return;
        require(!pred.guarded() && read.prefix() && read.sgpr == base && read.offset+read.bytes >= end);
        body = "    const device uint* nested" + std::to_string(owner) + " = b" +
               std::to_string(read.slot) + ";\n" + body;
        *this = {};
    }
};
}
