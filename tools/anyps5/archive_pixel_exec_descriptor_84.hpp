#pragma once

#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// The two arms partition a nonempty WQM mask. Both issue the same raw
// sampler read from an unchanged user pointer, even when only one arm
// runs. No particular lane proves which arm executes. Keep the original
// queue and validate each sample independently in PixelInputs.
struct PixelExecDescriptor84 {
    unsigned first{}, second{}, slot{};

    // A matched sampler does not authorize another conditional image.
    bool permits_sample(unsigned pc) const {
        return !first || pc == first+12 || pc >= second;
    }

    bool issue(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred,
               ScalarMemory& sm, PixelStageBuilder& stage, std::string& args, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        if (i.op != O::SLoadDwordx4 || i.family != F::SMEM || i.wordCount != 2 ||
            i.dataDwordCount != 4 || i.source0.kind != K::ScalarRegister ||
            i.destination.kind != K::ScalarRegister || i.source1.kind != K::Null ||
            (i.rawWords[1] >> 25) != 125 || !sm.direct(i.source0.reg,2) ||
            sm.pending_words().any() || pred.regions.size() != 1 ||
            pred.activity() != PixelPredicates::Activity::unresolved ||
            pred.saved == pred.none || !pred.copies.empty() || pred.expanding) return false;

        auto& arm = pred.regions.front();
        const unsigned dst = i.destination.reg, pc = i.programCounter;
        if (dst < i.source0.reg+2 && i.source0.reg < dst+4) return false;
        auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
        auto is = [&](unsigned p, O op, unsigned count = 1) {
            const auto* ins = at(p);
            return ins && ins->op == op && ins->wordCount == count && ins->unsupportedReason.empty();
        };
        auto wait = [&](unsigned p) {
            return is(p,O::SWaitcnt) && at(p)->rawWords[0] == 0xbf8cc07fu;
        };
        if (arm.alternate) {
            if (pc != second || arm.local_reload != dst) return false;
        } else {
            const unsigned flip = arm.target, other = flip+8;
            if (second || arm.restore == pred.none || arm.local_reload != pred.none ||
                arm.restore_pc || arm.filter_restore || arm.outer_restore ||
                !is(arm.start,O::SAndSaveexecB64) || at(arm.start)->source0.kind != K::VccLo ||
                !is(arm.start+4,O::SCbranchExecz) || at(arm.start+4)->branchTarget != flip ||
                pc != arm.start+12 || !is(pc-4,O::VMovB32) || !wait(pc+8) ||
                flip < pc+20 || !is(flip,O::SAndn2B64) ||
                at(flip)->rawWords[0] != (0x8afe7e00u | arm.restore) ||
                !is(flip+4,O::SCbranchExecz) || !is(other,O::SLoadDwordx4,2) ||
                at(other)->rawWords[0] != i.rawWords[0] || at(other)->rawWords[1] != i.rawWords[1] ||
                !wait(other+8)) return false;
            const unsigned restore = at(flip+4)->branchTarget;
            if (restore != other+20 || !is(restore,O::SMovB64) ||
                at(restore)->rawWords[0] != (0xbefe0400u | arm.restore) || !wait_vm(at(restore+4)))
                return false;

            // Require the same image and sampler in both arms. The normal
            // sample checks still reject unsupported derivative modes.
            if (!is(pc+12,O::ImageSample,2) || !is(other+12,O::ImageSample,2)) return false;
            const unsigned image = at(pc+12)->source1.reg;
            if (!sm.direct(image,8)) return false;
            for (auto p : {pc+12,other+12}) {
                const auto* sample = at(p);
                if (sample->imageDimension != RdnaImageDimension::Dim2D ||
                    sample->source1.kind != K::ScalarRegister || sample->source1.reg != image ||
                    sample->source2.kind != K::ScalarRegister || sample->source2.reg != dst) return false;
            }
            // No control or mask changes before the complement. Additional
            // scalar reads are not covered by this proof.
            for (unsigned p = pc+20; p < flip;) {
                const auto* op = at(p);
                if (!op || !op->wordCount || !op->unsupportedReason.empty()) return false;
                if (op->op != O::SWaitcnt && op->op != O::SLoadDwordx4 &&
                    op->family != F::MIMG &&
                    !((op->family == F::VOP1 || op->family == F::VOP2 || op->family == F::VOP3) &&
                      op->destination.kind == K::VectorRegister)) return false;
                p += 4*op->wordCount;
                if (p > flip) return false;
            }
            first = pc;
            second = other;
            arm.local_reload = dst;
            arm.full_wait_after_restore = true;
        }
        scalar_load(sm,stage.reads,args,i,dst);
        if (arm.alternate) require(stage.reads.back().slot == slot);
        else slot = stage.reads.back().slot;
        for (unsigned n = 0; n < 4; ++n) pred.overwrite(dst+n,require);
        return true;
    }

    static bool wait_vm(const ShaderRecompiler::RdnaInstruction* i) {
        return i && i->op == ShaderRecompiler::RdnaOpcode::SWaitcnt && i->wordCount == 1 &&
               i->unsupportedReason.empty() && i->rawWords[0] == 0xbf8c3f70u;
    }
};
}
