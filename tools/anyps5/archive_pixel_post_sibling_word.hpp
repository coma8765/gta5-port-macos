#pragma once

#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// A verified sibling chain restores its owner, leaving exactly the
// enclosing EXECZ arm. The next scalar word reuses the low save register.
// It is only a lane operand, never evidence that the wave issued a load.
struct PixelPostSiblingWord {
    unsigned join{}, root{}, saved{}, drain{};

    void remember(const PixelPredicates& pred) {
        join = pred.regions[1].target;
        saved = pred.regions[1].restore;
        root = pred.regions.front().start;
    }

    bool issue(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred,
               ScalarMemory& sm, const PixelStageBuilder& stage, PixelReadChoice& choices,
               const PixelInputs& inputs, std::string& body, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        if (!join || i.programCounter != join+4 || !choices.direct(&i) ||
            i.destination.kind != K::ScalarRegister || i.destination.reg != saved ||
            pred.regions.size() != 1 || pred.activity() != PixelPredicates::Activity::unresolved ||
            !choices.waiting.empty() || sm.pending_words().any() || inputs.issued != inputs.retired ||
            !sm.direct(i.source0.reg,4)) return false;
        const auto& arm = pred.regions.front();
        const auto* restore = FindInstructionAtProgramCounter(program,join);
        const auto* end = FindInstructionAtProgramCounter(program,arm.target);
        if (arm.start != root || arm.alternate || arm.restore_pc || arm.restore == pred.none ||
            !restore || restore->rawWords[0] != (0xbefe0400u | saved) ||
            !end || end->rawWords[0] != (0xbefe0400u | arm.restore)) return false;

        // The V# may be overwritten immediately after issue. Capture its
        // existing prefix now, without adding a read or growing the upload.
        if (!std::ranges::any_of(stage.reads,[&](const Read& r) {
            return r.prefix() && r.sgpr == i.source0.reg &&
                   uint64_t(r.offset)+r.bytes >= uint64_t(i.memoryOffset)+4;
        })) return false;

        // No scalar effects or mask changes to the destination until a
        // full pair write kills the word. A single multiply consumes it
        // immediately after the isolated drain. All other work is local.
        unsigned wait = 0;
        for (unsigned pc = i.programCounter+8; pc < arm.target;) {
            const auto* op = FindInstructionAtProgramCounter(program,pc);
            if (!op || !op->wordCount || !op->unsupportedReason.empty()) return false;
            pc += 4*op->wordCount;
            if (op->op == O::SWaitcnt) {
                if (wait || op->rawWords[0] != 0xbf8cc07fu) return false;
                wait = op->programCounter;
                continue;
            }
            if (wait && op->programCounter == wait+4) {
                if (op->op != O::VMulF32 || op->wordCount != 1 ||
                    op->source0.kind != K::ScalarRegister || op->source0.reg != saved ||
                    op->source1.kind != K::VectorRegister) return false;
                continue;
            }
            if (op->op == O::SAndB64 && wait && pred.pair(op->destination) &&
                pred.physical(op->destination) == saved) {
                choices.covered(i,pred.active_lanes(),nullptr,pred,sm,stage,body,require);
                drain = wait;
                return true;
            }
            for (const auto& src : {op->source0,op->source1,op->source2})
                if (src.kind == K::ScalarRegister && src.reg == saved) return false;
            switch (op->op) {
            case O::VCmpGeF32: case O::VCmpGtF32: case O::VCmpLtF32: case O::VCmpNeI32:
                if (!pred.pair(op->destination) || pred.physical(op->destination) == saved) return false;
                break;
            case O::VSubF32: case O::VAddF32: case O::VMulF32: case O::VMinF32:
            case O::VCndmaskB32: case O::VRcpF32:
                if (op->destination.kind != K::VectorRegister) return false;
                break;
            default: return false;
            }
        }
        return false;
    }
};
}
