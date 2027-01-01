#pragma once

#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// Replace an arm-local pair with two lane operands from an existing binding.
// This never decides EXECZ from a lane bit. An observing lane proves the
// fallthrough for itself. No scalar consumer may export a wave decision.
struct PixelSingleExecPair {
    unsigned drain{};

    static bool lane_math(const ShaderRecompiler::RdnaInstruction& i) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        if (i.destination.kind != RdnaOperandKind::VectorRegister) return false;
        switch (i.op) {
        case O::VMovB32: case O::VRcpF32: case O::VAddF32: case O::VSubF32:
        case O::VSubrevF32: case O::VMulF32: case O::VMacF32: case O::VMadF32:
        case O::VMadakF32: case O::VMadmkF32: case O::VMaxF32: case O::VMinF32:
        case O::VCndmaskB32: return true;
        default: return false;
        }
    }

    bool issue(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred,
               ScalarMemory& sm, const PixelStageBuilder& stage, PixelReadChoice& choices,
               std::string& body, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using F = RdnaInstructionFamily;
        using K = RdnaOperandKind;
        if (i.op != O::SBufferLoadDwordx2 || i.family != F::SMEM || i.wordCount != 2 ||
            i.dataDwordCount != 2 || i.source0.kind != K::ScalarRegister ||
            (i.rawWords[1] >> 25) != 125 || !pred.pair(i.destination) ||
            pred.regions.size() != 1 || pred.activity() != PixelPredicates::Activity::unresolved ||
            !choices.waiting.empty() || sm.pending_words().any() || !sm.direct(i.source0.reg,4))
            return false;
        const auto& arm = pred.regions.front();
        const auto* save = FindInstructionAtProgramCounter(program,arm.start);
        const auto* edge = FindInstructionAtProgramCounter(program,arm.start+4);
        const auto* restore = FindInstructionAtProgramCounter(program,arm.target);
        if (arm.alternate || arm.restore == pred.none || arm.local_reload != pred.none ||
            !save || save->op != O::SAndSaveexecB64 || !edge || edge->op != O::SCbranchExecz ||
            edge->branchTarget != arm.target || !restore ||
            restore->rawWords[0] != (0xbefe0400u | arm.restore)) return false;

        // Do not cross a prior split, mask change or other scalar issue.
        for (unsigned pc = arm.start+8; pc < i.programCounter;) {
            const auto* before = FindInstructionAtProgramCounter(program,pc);
            if (!before || !before->wordCount) return false;
            if (!lane_math(*before) && before->op != O::ImageSampleLzO &&
                !(before->op == O::SMovB32 && before->destination.kind == K::VccLo &&
                  before->source0.kind == K::LiteralConstant)) return false;
            pc += 4*before->wordCount;
        }
        if (!std::ranges::any_of(stage.reads,[&](const Read& r) {
            return r.prefix() && r.sgpr == i.source0.reg &&
                   uint64_t(r.offset)+r.bytes >= uint64_t(i.memoryOffset)+8;
        })) return false;

        // Prove an isolated full scalar drain and a straight-line lifetime.
        // The ordinary emitter checks every operand, including pending RAWs
        // and image descriptors. A full mask definition kills both literals.
        const unsigned dst = pred.physical(i.destination);
        unsigned wait = 0;
        for (unsigned pc = i.programCounter+8; pc < arm.target;) {
            const auto* next = FindInstructionAtProgramCounter(program,pc);
            if (!next || !next->wordCount || !next->unsupportedReason.empty()) return false;
            pc += 4*next->wordCount;
            if (next->op == O::SWaitcnt) {
                if (!wait) {
                    if (next->rawWords[0] != 0xbf8cc07fu) return false;
                    wait = next->programCounter;
                }
                continue;
            }
            if (next->op == O::ImageSampleLzO || (wait && next->op == O::ImageSample)) continue;
            if (lane_math(*next)) continue;
            if (!wait) return false;
            if (next->op == O::VCmpLtF32 || next->op == O::VCmpGeF32 ||
                next->op == O::SAndSaveexecB64 || next->op == O::SOrB64) {
                if (!pred.pair(next->destination)) return false;
                if (pred.physical(next->destination) == dst) break;
                if (next->op == O::SAndSaveexecB64) return false;
                continue;
            }
            if (next->op == O::SBfmB32 && next->source0.kind == K::IntegerInlineConstant &&
                next->source1.kind == K::IntegerInlineConstant &&
                (pred.physical(next->destination) & ~1u) != dst) continue;
            return false;
        }
        if (!wait) return false;
        choices.covered(i,pred.active_lanes(),nullptr,pred,sm,stage,body,require);
        drain = wait;
        return true;
    }
};
}
