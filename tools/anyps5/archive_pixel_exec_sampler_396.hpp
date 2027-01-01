#pragma once
#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// The complementary EXEC arm may reload an already bound sampler into
// scratch SGPRs. This proves ownership only. PixelInputs::sample still
// checks the coordinate definitions and derivative mode at the use.
inline bool pixel_exec_sampler_396(const ShaderRecompiler::RdnaProgram& program,
        const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred, ScalarMemory& sm,
        const PixelStageBuilder& stage, auto require) {
    using namespace ShaderRecompiler;
    using O = RdnaOpcode;
    using K = RdnaOperandKind;
    if (i.op != O::SLoadDwordx4 || i.wordCount != 2 || i.dataDwordCount != 4 ||
        i.destination.kind != K::ScalarRegister || i.source0.kind != K::ScalarRegister ||
        i.source1.kind != K::Null || pred.regions.size() != 1 || pred.expanding ||
        !pred.copies.empty() || pred.activity() != PixelPredicates::Activity::unresolved ||
        sm.pending_words().any()) return false;
    auto& arm = pred.regions.front();
    const unsigned pc = i.programCounter, dst = i.destination.reg, base = i.source0.reg;
    if (!arm.alternate || arm.restore != 106 || arm.local_reload != pred.none ||
        arm.first_wait.any() || arm.restore_pc || arm.outer_restore || arm.filter_restore ||
        pc != arm.start+8 || arm.target < pc+24 || dst < 32 || dst > 100 || dst%4 ||
        !sm.direct(base,2) || i.rawWords[0] != (0xf4080000u | dst<<6 | base>>1) ||
        (i.rawWords[1] & 0xfff00003u) != 0xfa000000u) return false;
    auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
    auto exact = [&](unsigned p, unsigned bits) {
        const auto* op = at(p);
        return op && op->wordCount == 1 && op->rawWords[0] == bits;
    };
    const auto* edge = at(arm.start+4);
    const auto* sample = at(pc+12);
    if (!exact(arm.start,0x8afe7e6a) || !edge || edge->op != O::SCbranchExecz ||
        edge->branchTarget != arm.target || !exact(arm.target,0xbefe046a) ||
        !exact(pc+8,0xbf8cc07f) || !sample || sample->wordCount != 2 ||
        (sample->op != O::ImageSample && sample->op != O::ImageSampleLz) ||
        sample->imageDimension != RdnaImageDimension::Dim2D ||
        sample->source2.reg != dst || !sm.direct(sample->source1.reg,8) ||
        !exact(pc+20,0xbf8c3f70)) return false;

    // No further scalar effects, memory operations or exits before the
    // restore. Keep the four private words exclusive to this sampler.
    for (unsigned p = pc+24; p < arm.target;) {
        const auto* op = at(p);
        if (!op || !op->wordCount || p+4*op->wordCount > arm.target ||
            op->destination.kind != K::VectorRegister ||
            (op->op != O::VMadF32 && op->op != O::VMacF32 &&
             op->op != O::VRcpF32 && op->op != O::VMulF32)) return false;
        for (const auto& arg : {op->source0,op->source1,op->source2})
            if (arg.kind == K::ScalarRegister && arg.reg >= dst && arg.reg < dst+4) return false;
        p += 4*op->wordCount;
    }

    // The earlier sample identifies the immutable read, even if its old
    // destination registers have since been recycled. Reissue against the
    // original prefix so ScalarMemory installs the same read index and
    // pending words without adding a binding or another texture argument.
    for (const auto& pair : stage.samples) {
        const int index = pair.sampler.load;
        if (index < 0 || size_t(index) >= stage.reads.size() ||
            pair != Sample{{-1,sample->source1.reg},{index,0}}) continue;
        const auto& r = stage.reads[index];
        if (!r.raw || r.parent != -1 || r.parent_word || r.soffset || r.program ||
            r.sgpr != base || r.bytes != 16 || r.offset != i.memoryOffset) continue;
        std::vector<Read> prefix(stage.reads.begin(),stage.reads.begin()+index);
        std::string args;
        scalar_load(sm,prefix,args,i,dst);
        require(prefix.back().slot == r.slot);
        for (unsigned n = 0; n < 4; ++n) pred.overwrite(dst+n,require);
        arm.local_reload = dst; // invalidated on both paths at EXEC restore
        return true;
    }
    return false;
}
}
