#pragma once
#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// The sibling image paths have rejoined, but the outer EXECZ can still
// bypass this word. Only its surviving lanes may observe the multiply.
struct PixelSiblingWord {
    unsigned drain{};

    bool issue(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred,
               ScalarMemory& sm, const PixelStageBuilder& stage, PixelReadChoice& choices,
               std::string& body, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        const unsigned pc = i.programCounter;
        if (i.op != O::SBufferLoadDword || i.dataDwordCount != 1 || pc < 200 ||
            pred.regions.size() != 1 || pred.activity() != PixelPredicates::Activity::unresolved ||
            sm.pending_words().any() || !choices.waiting.empty() || !sm.direct(12,4)) return false;
        const auto& outer = pred.regions.front();
        auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
        auto exact = [&](unsigned p, unsigned lo, unsigned hi = 0) {
            const auto* op = at(p);
            return op && op->wordCount == (hi ? 2 : 1) && op->rawWords[0] == lo &&
                   (!hi || op->rawWords[1] == hi);
        };
        if (outer.alternate || outer.restore_pc || outer.restore != 22 ||
            outer.local_reload != pred.none || outer.start+8 >= pc-200 || outer.target <= pc+124 ||
            !exact(outer.start,0xbe96246a) || !at(outer.start+4) ||
            at(outer.start+4)->op != O::SCbranchExecz ||
            at(outer.start+4)->branchTarget != outer.target || !exact(outer.target,0xbefe0416))
            return false;
        // The parent can skip both samples, or either sibling can bypass
        // its issue. No VM destination may be pending at the outer read.
        if (!exact(pc-200,0xbe9c246a) || !exact(pc-196,0xbf88002f) ||
            !exact(pc-188,0xbeea241a) || !exact(pc-184,0xbf880006) ||
            !exact(pc-164,0xf09c0808,0x00401300) || !exact(pc-156,0xbefe046a) ||
            !exact(pc-148,0xbeea2418) || !exact(pc-144,0xbf880006) ||
            !exact(pc-124,0xf09c0808,0x00401400) || !exact(pc-116,0xbefe046a) ||
            !exact(pc-112,0xbe9803ff,0x41000000) || !exact(pc-104,0xbf8c3f70) ||
            !exact(pc-4,0xbefe041c) || !exact(pc,0xf4200606,0xfa000018)) return false;

        // Snapshot the entry descriptor before the compares reuse s12:15.
        // One full drain, one lane-local use, then a complete mask write
        // destroys s24:25. No scalar vote can consume the projected value.
        if (!exact(pc+64,0xbf8cc07f) || !exact(pc+68,0x10021018) ||
            !exact(pc+124,0x87980e1a)) return false;
        for (unsigned p = pc+8; p < pc+124;) {
            const auto* op = at(p);
            if (!op || !op->wordCount || !op->unsupportedReason.empty()) return false;
            if (p != pc+64 && p != pc+68) {
                const auto& d = op->destination;
                if (op->op == O::VCmpGeF32 || op->op == O::VCmpGtF32 ||
                    op->op == O::VCmpNeI32 || op->op == O::VCmpLtF32) {
                    if (!pred.pair(d) || pred.physical(d) == 24) return false;
                } else if (d.kind != K::VectorRegister ||
                           (op->op != O::VSubF32 && op->op != O::VMulF32 &&
                            op->op != O::VCndmaskB32 && op->op != O::VAddF32 &&
                            op->op != O::VMinF32 && op->op != O::VRcpF32)) return false;
                for (const auto& src : {op->source0,op->source1,op->source2})
                    if (src.kind == K::ScalarRegister && (src.reg & ~1u) == 24) return false;
            }
            p += op->wordCount*4;
            if (p > pc+124) return false;
        }
        // covered checks the original mandatory prefix and validates the
        // instruction on scratch SMEM. The normal wait publishes the word.
        choices.covered(i,pred.active_lanes(),nullptr,pred,sm,stage,body,require);
        drain = pc+64;
        return true;
    }
};
}
