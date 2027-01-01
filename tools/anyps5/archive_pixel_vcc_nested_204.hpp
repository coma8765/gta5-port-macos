#pragma once

#include "archive_pixel_vcc_formatted_184.hpp"

namespace archive_graphics {
// Only the waited X comparison can supply this inner lane predicate.
// The enclosing VCCZ vote stays in the outer region while the normal
// save/EXECZ/restore handlers merge the conditional vector definitions.
inline bool pixel_vcc_nested_204(const ShaderRecompiler::RdnaProgram& program,
                                 const ShaderRecompiler::RdnaInstruction& i,
                                 const PixelVccFormatted184& formatted, unsigned first,
                                 unsigned other, unsigned join, const PixelPredicates& pred,
                                 const PixelInputs& inputs) {
    using namespace ShaderRecompiler;
    using O = RdnaOpcode;
    using K = RdnaOperandKind;
    if (!formatted.left || pred.regions.empty() || inputs.issued != inputs.retired) return false;
    const auto pc = i.programCounter;
    const auto read = pred.regions.front().alternate ? formatted.right : formatted.left;
    const auto start = read+20;
    auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
    if (pred.regions.size() == 1) {
        if (pc != start || i.op != O::SAndSaveexecB64 || pred.masks[106].bit.empty()) return false;
        // Each arm recycles the low pair of its own consumed child quad.
        // Check both bypass edges before accepting the first save.
        for (bool second : {false,true}) {
            const auto addr = (second ? formatted.right : formatted.left)+20;
            const auto* child = at((second ? other : first)+12);
            const auto* save = at(addr);
            const auto* edge = at(addr+4);
            if (!child || !save || !edge || save->op != O::SAndSaveexecB64 ||
                save->wordCount != 1 || !save->unsupportedReason.empty() ||
                save->source0.kind != K::VccLo || save->destination.kind != K::ScalarRegister ||
                save->destination.reg != child->destination.reg || !pred.pair(save->destination) ||
                save->rawWords[0] != (0xbe80246au | (save->destination.reg << 16)) ||
                edge->op != O::SCbranchExecz || edge->wordCount != 1 || !edge->unsupportedReason.empty() ||
                edge->branchTarget <= addr+8 || edge->branchTarget >= (second ? join : other-8))
                return false;
            const auto* restore = at(edge->branchTarget);
            if (!restore || restore->op != O::SMovB64 || restore->wordCount != 1 ||
                !restore->unsupportedReason.empty() ||
                restore->rawWords[0] != (0xbefe0400u | save->destination.reg)) return false;
        }
        return true;
    }
    if (pred.regions.size() != 2) return false;
    const auto& inner = pred.regions.back();
    const bool reload = inner.local_reload != pred.none;
    if (inner.start != start || inner.alternate ||
        inner.written != (reload ? std::bitset<108>(15) << inner.local_reload : std::bitset<108>{}) ||
        inner.condition != pred.masks[106].bit || inner.restore == pred.none) return false;
    if (pc == start+4) return i.op == O::SCbranchExecz;
    if (pc == inner.target) return i.op == O::SMovB64;
    if (pc >= inner.target) return false;
    if (reload && pc == start+16) return i.op == O::SWaitcnt;
    // A waited parent does not grant access to its child. Keep the
    // independent scalar activity and binding checks for this request.
    if (reload && pc == start+20 && i.op == O::SBufferLoadDwordx2)
        return i.source0.reg == inner.local_reload;
    // Pass the first raw quad to the independent scalar path. Neither
    // this save nor its uniform outer vote establishes a binding.
    if (i.op == O::SLoadDwordx4) return pc == start+8;
    if (i.destination.kind != K::VectorRegister || i.destination.reg == at(read)->destination.reg)
        return false;
    switch (i.op) {
    case O::VMovB32: case O::VSubF32: case O::VMulF32: case O::VMacF32:
    case O::VSqrtF32: case O::VMadF32: return true;
    default: return false;
    }
}
}
