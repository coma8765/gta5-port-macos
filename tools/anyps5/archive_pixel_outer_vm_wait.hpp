#pragma once
#include "archive_pixel_predicates.hpp"

namespace archive_graphics {
// The bypass reaches the restore with an empty queue. The other exit
// carries only the adjacent level-zero RGB sample. Move the common drain
// across the EXEC write on that exit only, before guard() drops its queue.
// Leave the saved values intact for the ordinary per-lane join.
inline bool pixel_outer_vm_wait(const ShaderRecompiler::RdnaProgram& program, unsigned pc,
                                const PixelPredicates& pred, const PixelInputs& inputs) {
    using namespace ShaderRecompiler;
    using O = RdnaOpcode;
    if (pred.regions.size() != 1 || inputs.skipped.size() != 1 || pred.expanding ||
        !pred.copies.empty() || pc < 16) return false;
    const auto& arm = pred.regions.front();
    if (arm.target != pc || arm.start > pc-16 || arm.restore != 22 || arm.alternate ||
        arm.outer_restore || arm.restore_pc || arm.discarded || arm.filter_restore ||
        arm.condition.empty() || arm.condition == "false") return false;
    auto at = [&](unsigned pos, O op, unsigned words = 1) {
        const auto* i = FindInstructionAtProgramCounter(program,pos);
        return i && i->op == op && i->wordCount == words && i->unsupportedReason.empty() ? i : nullptr;
    };
    const auto* save = at(arm.start,O::SAndSaveexecB64);
    const auto* branch = at(arm.start+4,O::SCbranchExecz);
    const auto* sample = at(pc-8,O::ImageSample,2);
    const auto* restore = at(pc,O::SMovB64);
    const auto* wait = at(pc+4,O::SWaitcnt);
    if (!save || (save->rawWords[0] & ~255u) != 0xbe962400u ||
        !branch || branch->branchTarget != pc ||
        !sample || sample->rawWords[0] != 0xf09c0708u || sample->rawWords[1] != 0x00400003u ||
        !restore || restore->rawWords[0] != 0xbefe0416u ||
        !wait || wait->rawWords[0] != 0xbf8c3f70u) return false;

    const auto& entry = inputs.skipped.front().entry;
    if (entry.issued != entry.retired || inputs.retired < entry.issued ||
        inputs.issued != inputs.retired+1 || !inputs.issued) return false;
    for (unsigned r = 0; r < inputs.pending.size(); ++r) {
        if (entry.pending[r] || inputs.pending[r] != (r < 3 ? inputs.issued : 0u)) return false;
        if (r < 3 && (arm.before[r].empty() || inputs.regs[r].empty() ||
                      inputs.regs[r] == arm.before[r] || inputs.partial[r])) return false;
    }
    return true;
}
}
