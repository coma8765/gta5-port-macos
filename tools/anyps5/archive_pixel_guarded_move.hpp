#pragma once

#include "archive_pixel_predicates.hpp"

namespace archive_graphics {
// Two sibling EXECZ arms each replace one fallback VGPR with a level-zero
// sample. A lane may take either arm, both or neither. The existing lane
// joins select values. Keep a conservative union of pending destinations
// until the common vmcnt(0), where every possible issue count agrees.
inline void pixel_guarded_move(const ShaderRecompiler::RdnaProgram& program, unsigned pc,
                               const PixelPredicates& pred, PixelInputs& inputs) {
    using namespace ShaderRecompiler;
    using O = RdnaOpcode;
    using K = RdnaOperandKind;
    if (pc < 48 || pred.regions.size() != 3 || inputs.skipped.size() != 3) return;
    const auto& arm = pred.regions.back();
    const auto& parent = pred.regions[1];
    const auto move = parent.start + 48;
    const bool first = pc+4 == move;
    if ((!first && pc != move+36) || arm.start+32 != pc || arm.target != pc ||
        arm.restore != 106 || arm.alternate || arm.outer_restore || arm.restore_pc ||
        parent.restore == pred.none || parent.alternate || parent.restore_pc) return;

    auto at = [&](unsigned pos, O op, unsigned words = 1) -> const RdnaInstruction* {
        const auto* i = FindInstructionAtProgramCounter(program,pos);
        return i && i->op == op && i->wordCount == words && i->unsupportedReason.empty() ? i : nullptr;
    };
    const auto* edge = at(parent.start+4,O::SCbranchExecz);
    if (!at(parent.start,O::SAndSaveexecB64) || !edge || edge->branchTarget != parent.target) return;
    unsigned drain = move+40;
    if (const auto* literal = at(drain,O::SMovB32,2)) {
        if (literal->destination.kind != K::ScalarRegister ||
            literal->source0.kind != K::LiteralConstant) return;
        drain += 8;
    }
    const auto* wait = at(drain,O::SWaitcnt);
    if (!wait || wait->rawWords[0] != 0xbf8c3f70u || drain >= parent.target) return;

    // No branch may skip the drain after an issue. Between the restores,
    // ordinary get/put checks still reject every pending RAW and WAW.
    std::array<unsigned,2> dst{};
    for (unsigned n = 0; n < 2; ++n) {
        const unsigned start = move-40+40*n;
        const auto* copy = at(start,O::VMovB32);
        const auto* save = at(start+4,O::SAndSaveexecB64);
        const auto* branch = at(start+8,O::SCbranchExecz);
        const auto* sample = at(start+28,O::ImageSample,2);
        const auto* restore = at(start+36,O::SMovB64);
        if (!copy || copy->source0.kind != K::VectorRegister ||
            copy->destination.kind != K::VectorRegister ||
            !save || save->destination.kind != K::VccLo ||
            !branch || branch->branchTarget != start+36 ||
            !sample || sample->rawWords[0] != 0xf09c0808u ||
            copy->destination.reg >= inputs.pending.size() || copy->destination.reg < 2 ||
            sample->destination.reg != copy->destination.reg || (sample->rawWords[1] & 255u) ||
            !restore || restore->rawWords[0] != 0xbefe046au) return;
        dst[n] = copy->destination.reg;
        for (unsigned k = start+12; k < start+28; k += 4) {
            const auto* clamp = at(k,O::VMinF32);
            if (!clamp) clamp = at(k,O::VMaxF32);
            if (!clamp || clamp->destination.kind != K::VectorRegister ||
                clamp->destination.reg > 1) return;
        }
    }
    if (dst[0] == dst[1]) return;
    auto& entry = inputs.skipped.back().entry;
    if (inputs.issued != entry.issued+1 || inputs.retired != entry.retired ||
        inputs.pending[dst[first ? 0 : 1]] != inputs.issued) return;
    // The first split must start empty. Only the first sample can be
    // outstanding at the second split. A bypass may have no issue at all.
    if (entry.issued != entry.retired &&
        (first || entry.issued != entry.retired+1 || entry.pending[dst[0]] != entry.issued)) return;
    entry = static_cast<const ReadQueue&>(inputs);
}
}
