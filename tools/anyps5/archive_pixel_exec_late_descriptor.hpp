#pragma once

#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// An EXECZ arm reloads a descriptor for one indexed X read. The prior
// unconditional view already binds every record, including on the bypass.
// Never extend this to indirect scalar spans, which bind only exact bytes.
struct PixelExecLateDescriptor {
    std::optional<unsigned> consumer;

    void consume(const ShaderRecompiler::RdnaInstruction& i, PixelInputs& inputs,
                 PixelStageBuilder& stage, std::string& body, ScalarMemory& sm,
                 auto get, auto put, auto require, const std::string& active) {
        const auto views = stage.buffers.size();
        inputs.buffer_load(i,stage,body,sm,get,put,require,active,true);
        require(stage.buffers.size() == views);
        // Neither the old nor the reloaded words are available after this use.
        for (unsigned n = 0; n < 4; ++n) sm.invalidate(i.source1.reg+n);
        consumer.reset();
    }

    bool issue(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred, unsigned first_latch_target,
               ScalarMemory& sm, PixelStageBuilder& stage, std::string& args, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        if (consumer || first_latch_target <= i.programCounter+24 ||
            i.op != O::SLoadDwordx4 || i.wordCount != 2 || i.dataDwordCount != 4 ||
            i.source0.kind != K::ScalarRegister || i.destination.kind != K::ScalarRegister ||
            (i.rawWords[1] >> 25) != 125 || !sm.direct(i.source0.reg,2) ||
            sm.pending_words().any() || pred.regions.size() != 1 ||
            pred.activity() != PixelPredicates::Activity::unresolved) return false;
        auto& arm = pred.regions.front();
        const auto pc = i.programCounter;
        auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
        const auto* save = at(arm.start);
        const auto* edge = at(arm.start+4);
        const auto* add = at(arm.start+8);
        const auto* restore = at(arm.target);
        if (arm.alternate || arm.local_reload != pred.none || arm.restore == pred.none ||
            !save || save->op != O::SAndSaveexecB64 || !edge || edge->op != O::SCbranchExecz ||
            edge->branchTarget != arm.target || !restore ||
            restore->rawWords[0] != (0xbefe0400u | arm.restore) ||
            !add || add->op != O::VAddNcU32 || add->wordCount != 1 || pc != arm.start+12)
            return false;

        // No scalar issue, EXEC change or use of the pending quad in the gap.
        const auto* cmp = at(pc+8);
        if (!cmp || cmp->op != O::VCmpEqU32 || cmp->wordCount != 1 ||
            cmp->destination.kind != K::VccLo || (cmp->rawWords[0] & 511u) != 129) return false;
        for (unsigned delta : {12u,16u}) {
            const auto* mov = at(pc+delta);
            if (!mov || mov->op != O::VMovB32 || mov->wordCount != 1 ||
                (mov->rawWords[0] & 511u) != 128) return false;
        }
        const auto* wait = at(pc+20);
        const auto* use = at(pc+24);
        const auto dst = i.destination.reg;
        if (!wait || wait->rawWords[0] != 0xbf8cc07fu || !use || pc+32 > arm.target ||
            use->op != O::BufferLoadFormatX || use->rawWords[0] != 0xe0002000u ||
            (use->rawWords[1] & 0xffe00000u) != 0x80000000u || use->source1.reg != dst)
            return false;

        // Match the first identical definition selected by buffer_load(paired_x).
        const auto owner = std::ranges::find_if(stage.reads,[&](const Read& r) {
            return r.raw && r.parent == -1 && !r.program && !r.soffset &&
                   r.sgpr == i.source0.reg && r.offset == i.memoryOffset && r.bytes == 16;
        });
        if (owner == stage.reads.end()) return false;
        const DescriptorRef ref{int(owner-stage.reads.begin()),0};
        if (!std::ranges::any_of(stage.buffers,[&](const IndexedBuffer& b) {
            return b.descriptor == ref && !b.base_offset && b.typed == TypedFormat::none &&
                   b.formatted_words == 1 && b.extent >= 4;
        })) return false;
        const auto slot = owner->slot;
        scalar_load(sm,stage.reads,args,i,dst);
        require(stage.reads.back().slot == slot);
        for (unsigned n = 0; n < 4; ++n) pred.overwrite(dst+n,require);
        arm.local_reload = dst;
        consumer = pc+24;
        return true;
    }
};
}
