#pragma once

#include "archive_pixel_guarded_read.hpp"
#include "archive_pixel_vcc_formatted_184.hpp"
#include "archive_pixel_vcc_nested_204.hpp"

namespace archive_graphics {
// A uniform VCCZ chooses one of two straight-line prefixes. Both need
// the same raw quad and the same two children, even with different SGPR
// allocations. Keep the real issue/wait order and the original VGPR join.
struct PixelVccDescriptor72 {
    unsigned first{}, other{}, join{};
    int owner = -1;
    PixelVccFormatted184 formatted;
    std::bitset<108> waiting;

    bool match(const ShaderRecompiler::RdnaProgram& program, unsigned pc,
               const PixelPredicates& pred, const ScalarMemory& sm) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        if (pred.regions.size() != 1 || pred.activity() != PixelPredicates::Activity::unresolved ||
            pred.expanding || !pred.copies.empty() || sm.pending_words().any()) return false;
        const auto& r = pred.regions.front();
        if (r.restore != pred.none || r.alternate || r.written.any() || r.start+8 != pc ||
            r.target < pc+56 || !pred.masks[106].uniform || pred.masks[106].bit != r.condition)
            return false;
        auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
        auto is = [&](unsigned p, O op, unsigned words) {
            const auto* i = at(p);
            return i && i->op == op && i->wordCount == words && i->unsupportedReason.empty();
        };
        const auto jump = r.target-4;
        if (!is(r.start,O::SCbranchVccz,1) || at(r.start)->branchTarget != r.target ||
            !is(jump,O::SBranch,1) || at(jump)->branchTarget < r.target+56 ||
            !at(at(jump)->branchTarget)) return false;

        const auto second = r.target+4;
        for (unsigned base : {pc,second}) {
            if (!is(base-4,O::VMovB32,1) || !is(base,O::SLoadDwordx4,2) ||
                !is(base+12,O::SBufferLoadDwordx4,2) || !is(base+24,O::VMadF32,2) ||
                !is(base+32,O::VMadF32,2) || !is(base+40,O::SBufferLoadDwordx2,2)) return false;
            const auto& parent = *at(base);
            const auto& quad = *at(base+12);
            const auto& pair = *at(base+40);
            const unsigned ptr = parent.source0.reg, dst = parent.destination.reg;
            if (!sm.direct(ptr,2) || ptr != at(pc)->source0.reg ||
                parent.destination.kind != K::ScalarRegister || quad.destination.kind != K::ScalarRegister ||
                pair.destination.kind != K::VccLo || quad.source0.reg != dst || pair.source0.reg != dst ||
                (dst < ptr+2 && ptr < dst+4) ||
                (quad.destination.reg < dst+4 && dst < quad.destination.reg+4) ||
                (quad.destination.reg < ptr+2 && ptr < quad.destination.reg+4)) return false;
            for (unsigned delta : {0u,12u,40u}) {
                const auto& load = *at(base+delta);
                if (load.family != F::SMEM || load.source0.kind != K::ScalarRegister ||
                    load.source1.kind != K::Null || load.dataDwordCount != (delta == 40 ? 2 : 4) ||
                    load.rawWords[1] >> 25 != 125 || load.rawWords[1] != at(pc+delta)->rawWords[1] ||
                    load.memoryOffset != at(pc+delta)->memoryOffset ||
                    !is(base+delta+8,O::SWaitcnt,1) || at(base+delta+8)->rawWords[0] != 0xbf8cc07fu)
                    return false;
            }
        }
        first = pc;
        other = second;
        join = at(jump)->branchTarget;
        return true;
    }

    // Never let a definition from one route reach the other route or
    // the common suffix. Only the paired X reads may add memory effects.
    void check(const ShaderRecompiler::RdnaProgram& program, const ShaderRecompiler::RdnaInstruction& i,
               const PixelPredicates& pred, const PixelInputs& inputs, ScalarMemory& sm, auto require) {
        using namespace ShaderRecompiler;
        using F = RdnaInstructionFamily;
        if (!join) return;
        if (pixel_vcc_nested_204(program,i,formatted,first,other,join,pred,inputs)) return;
        const auto pc = i.programCounter;
        require(pred.regions.size() == 1);
        const auto& r = pred.regions.front();
        if (pc == other-8 || pc == join) {
            require(r.alternate == (pc == join) && waiting.none() && sm.pending_words().none());
            for (unsigned n = 0; n < r.written.size(); ++n)
                if (r.written[n]) sm.invalidate(n);
            if (pc == join) *this = {};
        } else if (pc >= (r.alternate ? other : first)+52) {
            if (formatted.step(program,i,first,other,join,r.alternate,sm)) return;
            require((i.family == F::VOP1 || i.family == F::VOP2 || i.family == F::VOP3) &&
                    i.destination.kind == RdnaOperandKind::VectorRegister);
        }
    }

    bool issue(const ShaderRecompiler::RdnaProgram& program, const ShaderRecompiler::RdnaInstruction& i,
               PixelPredicates& pred, ScalarMemory& sm, PixelStageBuilder& stage,
               std::string& args, auto require) {
        if (pred.regions.size() != 1) return false;
        if (!join && (i.op != ShaderRecompiler::RdnaOpcode::SLoadDwordx4 ||
                      !match(program,i.programCounter,pred,sm))) return false;
        const bool alternate = pred.regions.front().alternate;
        const auto delta = i.programCounter-(alternate ? other : first);
        require((delta == 0 || delta == 12 || delta == 40) && waiting.none() && sm.pending_words().none());
        const auto dst = pred.physical(i.destination);
        scalar_load(sm,stage.reads,args,i,dst);
        const auto& read = stage.reads.back();
        require(!read.program && !read.soffset && !read.parent_word);
        if (!delta) {
            require(read.raw && read.parent == -1);
            if (alternate) require(owner >= 0 && read.slot == stage.reads[owner].slot);
            owner = int(stage.reads.size()-1);
        } else require(!read.raw && owner >= 0 && read.parent == owner);
        for (unsigned n = 0; n < i.dataDwordCount; ++n) {
            pred.overwrite(dst+n,require);
            waiting.set(dst+n);
        }
        return true;
    }
};
}
