#pragma once

#include "archive_pixel_sibling_join.hpp"

namespace archive_graphics {
// Inside a union of two lane masks, each sibling saves EXEC to VCC,
// samples one word and restores EXEC. The union itself exits through
// the enclosing saved pair, so neither local save must survive its arm.
// Fallbacks are already live before the union (no move between arms).
inline void pixel_sibling_save(const ShaderRecompiler::RdnaProgram& program, unsigned pc,
                               const PixelPredicates& pred, PixelInputs& inputs) {
    using namespace ShaderRecompiler;
    using O = RdnaOpcode;
    using K = RdnaOperandKind;
    const auto depth = pred.regions.size();
    if (depth < 4 || inputs.skipped.size() != depth || pred.expanding) return;
    const auto& outer = pred.regions[1];
    const auto& parent = pred.regions[depth-2];
    const auto& arm = pred.regions.back();
    const unsigned start = parent.start;
    if (start < 4 || !parent.outer_restore || parent.restore != 106 || parent.alternate ||
        parent.target != outer.target || outer.restore == pred.none || outer.restore == 106 ||
        parent.target <= start+80 || arm.target != pc || arm.start+32 != pc ||
        arm.restore != 106 || arm.outer_restore || arm.alternate || arm.restore_pc) return;
    const bool first = pc == start+40;
    if (!first && pc != start+76) return;

    auto at = [&](unsigned pos, O op, unsigned words = 1) -> const RdnaInstruction* {
        const auto* i = FindInstructionAtProgramCounter(program,pos);
        return i && i->op == op && i->wordCount == words && i->unsupportedReason.empty() ? i : nullptr;
    };
    const auto* combine = at(start-4,O::SOrB64);
    const auto* save = at(start,O::SAndSaveexecB64);
    const auto* skip = at(start+4,O::SCbranchExecz);
    const auto* restore = at(parent.target,O::SMovB64);
    const auto drain = depth == 4 ? start+80 : pixel_sibling_drain(program,start,parent.target);
    const auto* wait = drain ? at(drain,O::SWaitcnt) : nullptr;
    if (!combine || combine->destination.kind != K::VccLo ||
        !save || save->rawWords[0] != 0xbeea246au || !skip || skip->branchTarget != parent.target ||
        !restore || restore->rawWords[0] != (0xbefe0400u | outer.restore) ||
        !wait || wait->rawWords[0] != 0xbf8c3f70u) return;

    std::array<unsigned,2> dst{};
    for (unsigned n = 0; n < 2; ++n) {
        const unsigned base = start+8+36*n;
        const auto& mask = n ? combine->source1 : combine->source0;
        const auto* local = at(base,O::SAndSaveexecB64);
        const auto* branch = at(base+4,O::SCbranchExecz);
        const auto* sample = at(base+24,O::ImageSample,2);
        const auto* end = at(base+32,O::SMovB64);
        if (mask.kind != K::ScalarRegister || !pred.pair(mask) || pred.masks[mask.reg].bit.empty() ||
            !local || local->rawWords[0] != (0xbeea2400u | mask.reg) ||
            !branch || branch->branchTarget != base+32 ||
            !sample || sample->rawWords[0] != 0xf09c0808u || (sample->rawWords[1] & 255u) ||
            !end || end->rawWords[0] != 0xbefe046au) return;
        dst[n] = sample->destination.reg;
        if (dst[n] < 2 || dst[n] >= parent.before.size() || parent.before[dst[n]].empty()) return;
        // Only coordinate arithmetic may overlap the first sample.
        // PixelInputs::get rejects a pending source on either arm.
        for (unsigned k = base+8; k < base+24; k += 4) {
            const auto* coord = at(k,O::VMinF32);
            if (!coord) coord = at(k,O::VMaxF32);
            if (!coord || coord->destination.kind != K::VectorRegister ||
                coord->destination.reg > 1) return;
        }
    }
    if (dst[0] == dst[1]) return;

    // Keep the maximum outstanding set through guard(), even on the
    // bypass. Lane values still join normally. There is no partial wait
    // or intervening consumer before the common vmcnt(0).
    auto& entry = inputs.skipped.back().entry;
    if (inputs.issued != entry.issued+1 || inputs.retired != entry.retired ||
        inputs.pending[dst[first ? 0 : 1]] != inputs.issued) return;
    if (entry.issued != entry.retired &&
        (first || entry.issued != entry.retired+1 || entry.pending[dst[0]] != entry.issued)) return;
    entry = static_cast<const ReadQueue&>(inputs);
}
}
