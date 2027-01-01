#pragma once

#include "archive_pixel_predicates.hpp"

namespace archive_graphics {
// A scalar constant may replace the first mask after both local EXEC
// restores. It cannot consume a texel or change EXEC. The normal scalar
// emitter checks the destination and invalidates the old mask.
inline unsigned pixel_sibling_drain(const ShaderRecompiler::RdnaProgram& program,
                                    unsigned start, unsigned target) {
    using namespace ShaderRecompiler;
    using O = RdnaOpcode;
    using K = RdnaOperandKind;
    if (start < 4 || target <= start || target-start <= 80) return 0;
    const auto* i = FindInstructionAtProgramCounter(program,start+80);
    if (!i || !i->unsupportedReason.empty()) return 0;
    if (i->op == O::SWaitcnt) return start+80;
    const auto* masks = FindInstructionAtProgramCounter(program,start-4);
    if (!masks || masks->op != O::SOrB64 || masks->source0.kind != K::ScalarRegister ||
        i->destination.kind != K::ScalarRegister || i->destination.reg != masks->source0.reg) return 0;
    const bool literal = i->op == O::SMovB32 && i->wordCount == 2 &&
                         i->source0.kind == K::LiteralConstant;
    const bool field = i->op == O::SBfmB32 && i->wordCount == 1 &&
                       i->source0.kind == K::IntegerInlineConstant &&
                       i->source1.kind == K::IntegerInlineConstant;
    if ((!literal && !field) || target-start <= 80+4*i->wordCount) return 0;
    return start+80+4*i->wordCount;
}

// Follow only consecutive VCC saves that all bypass to the same protected
// SGPR pair. Each inner save is dead at the common target. The ordinary
// join loop selects VGPR values from inside out before restoring EXEC.
inline bool pixel_sibling_join(const ShaderRecompiler::RdnaProgram& program,
                               const ShaderRecompiler::RdnaInstruction& branch,
                               const PixelPredicates& pred, const PixelInputs& inputs) {
    using namespace ShaderRecompiler;
    using O = RdnaOpcode;
    const auto depth = pred.regions.size();
    if (depth < 4 || inputs.skipped.size() != depth || inputs.issued != inputs.retired ||
        pred.expanding || !pred.copies.empty()) return false;
    const auto& owner = pred.regions[1];
    const auto target = branch.branchTarget;
    const auto* restore = FindInstructionAtProgramCounter(program,target);
    const auto* owner_save = FindInstructionAtProgramCounter(program,owner.start);
    const auto* owner_edge = FindInstructionAtProgramCounter(program,owner.start+4);
    if (!owner_save || owner_save->op != O::SAndSaveexecB64 ||
        !owner_edge || owner_edge->op != O::SCbranchExecz || owner_edge->branchTarget != target ||
        owner.target != target || owner.restore > 100 || owner.discarded ||
        owner.outer_restore || owner.restore_pc || owner.alternate || !restore ||
        restore->op != O::SMovB64 || restore->wordCount != 1 ||
        restore->rawWords[0] != (0xbefe0400u | owner.restore)) return false;
    for (size_t n = 2; n < depth; ++n) {
        const auto& r = pred.regions[n];
        if (r.start < 4 || r.restore != 106 || r.alternate || r.restore_pc || r.discarded ||
            (n+1 < depth && (!r.outer_restore || r.target != target))) return false;
        const auto* combine = FindInstructionAtProgramCounter(program,r.start-4);
        const auto* save = FindInstructionAtProgramCounter(program,r.start);
        const auto* edge = FindInstructionAtProgramCounter(program,r.start+4);
        if (!combine || combine->op != O::SOrB64 || combine->destination.kind != RdnaOperandKind::VccLo ||
            !save || save->rawWords[0] != 0xbeea246au || !edge ||
            edge->op != O::SCbranchExecz || edge->branchTarget != target) return false;
        const unsigned drain = pixel_sibling_drain(program,r.start,target);
        if (!drain || (n+1 < depth && drain >= pred.regions[n+1].start)) return false;
        const auto* wait = FindInstructionAtProgramCounter(program,drain);
        if (!wait || wait->rawWords[0] != 0xbf8c3f70u) return false;
        // Prove both local bypasses even when one mask is known empty.
        // pixel_sibling_save validates issued texels and queue ownership.
        for (unsigned k = 0; k < 2; ++k) {
            const auto& mask = k ? combine->source1 : combine->source0;
            const unsigned base = r.start+8+36*k;
            const auto* local = FindInstructionAtProgramCounter(program,base);
            const auto* skip = FindInstructionAtProgramCounter(program,base+4);
            const auto* end = FindInstructionAtProgramCounter(program,base+32);
            if (mask.kind != RdnaOperandKind::ScalarRegister || !pred.pair(mask) ||
                !local || local->rawWords[0] != (0xbeea2400u | mask.reg) ||
                !skip || skip->op != O::SCbranchExecz || skip->branchTarget != base+32 ||
                !end || end->rawWords[0] != 0xbefe046au) return false;
        }
    }
    return true;
}
}
