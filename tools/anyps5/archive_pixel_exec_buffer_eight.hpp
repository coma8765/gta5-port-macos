#pragma once

#include "archive_pixel_single_exec_pair.hpp"

namespace archive_graphics {
// A lane observing a vector operand proves its own fallthrough, not the
// activity of the wave. Require a direct prefix on the bypass too. The
// two loads either share one scalar drain or have separate full drains.
struct PixelExecBufferEight {
    unsigned second{}, drain{}, owner{}, base{}, end{};

    bool match(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, const PixelPredicates& pred,
               const PixelStageBuilder& stage) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        const auto& arm = pred.regions.front();
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const auto* cmp = arm.start >= 4 ? at(arm.start-4) : nullptr;
        const auto* save = at(arm.start);
        const auto* edge = at(arm.start+4);
        const auto* restore = at(arm.target);
        if (arm.alternate || arm.restore == pred.none || arm.outer_restore || arm.filter_restore ||
            arm.restore_pc || arm.local_reload != pred.none || !save || save->op != O::SAndSaveexecB64 ||
            !cmp || cmp->wordCount != 1 || cmp->destination.kind != K::VccLo ||
            save->source0.kind != K::VccLo || save->wordCount != 1 ||
            !edge || edge->op != O::SCbranchExecz || edge->branchTarget != arm.target ||
            !restore || restore->op != O::SMovB64 || restore->wordCount != 1 ||
            restore->rawWords[0] != (0xbefe0400u | arm.restore)) return false;

        const bool shared = cmp->op == O::VCmpNltF32;
        if (!shared && cmp->op != O::VCmpLtU32) return false;
        const unsigned first = i.programCounter, sgpr = i.source0.reg;
        unsigned sibling = 0, limit = i.memoryOffset+32, last = 0;
        bool waiting = false;
        for (unsigned pc = arm.start+8; pc < arm.target;) {
            const auto* op = at(pc);
            if (!op || !op->wordCount || !op->unsupportedReason.empty() ||
                pc+4*op->wordCount > arm.target) return false;
            const auto kind = op->op;
            if (pc == first) {
                waiting = true;
            } else if (op->family == F::SMEM) {
                if (pc < first || sibling || op->source0.kind != K::ScalarRegister ||
                    op->source0.reg != sgpr || op->source1.kind != K::Null ||
                    op->wordCount != 2 || (op->rawWords[1] >> 25) != 125) return false;
                if (waiting) {
                    if (!shared || pc != first+8 || kind != O::SBufferLoadDword ||
                        op->destination.kind != K::VccLo) return false;
                } else if (shared || kind != O::SBufferLoadDwordx4 ||
                           op->destination.kind != K::ScalarRegister) return false;
                sibling = pc;
                limit = std::max(limit,op->memoryOffset+4u*op->dataDwordCount);
                waiting = true;
            } else if (kind == O::SWaitcnt) {
                if (op->wordCount != 1) return false;
                if (waiting) {
                    if (op->rawWords[0] != 0xbf8cc07fu) return false;
                    last = pc;
                    waiting = false;
                }
            } else {
                // Only lane arithmetic may overlap a shared scalar batch.
                // The normal emitter still validates every pending source.
                const bool arithmetic = PixelSingleExecPair::lane_math(*op) ||
                    (op->destination.kind == K::VectorRegister &&
                     (kind == O::VAddNcU32 || kind == O::VMed3F32 || kind == O::VRsqF32));
                const bool mask = (kind == O::VCmpLtF32 || kind == O::VCmpGtF32 ||
                                   kind == O::SOrB64) && pred.pair(op->destination);
                const bool allowed = shared ? (sibling && !waiting && (kind == O::ImageSample || mask))
                    : (kind == O::VInterpP1F32 || kind == O::VInterpP2F32 || kind == O::BufferLoadDword);
                if (!arithmetic && !allowed) return false;
            }
            pc += 4*op->wordCount;
        }
        if (!sibling || waiting || !last) return false;

        // A later unconditional word can own both ranges. Its real slot
        // and reaching definition are checked by commit, never predicted.
        unsigned candidate = 0;
        if (!std::ranges::any_of(stage.reads,[&](const Read& r) {
                return r.prefix() && r.sgpr == sgpr && r.offset+r.bytes >= limit;
            })) {
            if (shared) return false;
            for (unsigned pc = arm.target+4; const auto* op = at(pc); pc += 4*op->wordCount) {
                if (!op->wordCount || !op->unsupportedReason.empty() ||
                    (op->family == F::SOPP && op->op != O::SWaitcnt && op->op != O::SNop)) break;
                if (PixelReadChoice::direct(op) && op->source0.reg == sgpr &&
                    op->memoryOffset >= limit-4) {
                    candidate = pc;
                    break;
                }
                if (op->destination.kind == K::ScalarRegister) {
                    if (op->family != F::SMEM) break;
                    const auto dst = op->destination.reg;
                    if (dst < sgpr+4 && sgpr < dst+op->dataDwordCount) break;
                }
            }
            if (!candidate) return false;
        }
        second = sibling;
        drain = last;
        owner = candidate;
        base = sgpr;
        end = limit;
        return true;
    }

    bool issue(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, PixelPredicates& pred,
               ScalarMemory& sm, const PixelStageBuilder& stage, PixelReadChoice& choices,
               std::string& body, auto require) {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        if (pred.regions.size() != 1 || pred.activity() != PixelPredicates::Activity::unresolved ||
            !pred.copies.empty() || pred.expanding || sm.pending_words().any() ||
            i.family != RdnaInstructionFamily::SMEM || i.wordCount != 2 ||
            i.source0.kind != K::ScalarRegister || i.source1.kind != K::Null ||
            (i.rawWords[1] >> 25) != 125 || !sm.direct(i.source0.reg,4)) return false;
        if (second) {
            if (i.programCounter != second) return false;
            second = 0;
        } else if (owner || !choices.waiting.empty() || i.op != RdnaOpcode::SBufferLoadDwordx8 ||
                   i.dataDwordCount != 8 || i.destination.kind != K::ScalarRegister ||
                   !match(program,i,pred,stage)) return false;

        if (!owner) {
            choices.covered(i,pred.active_lanes(),nullptr,pred,sm,stage,body,require);
            return true;
        }
        auto scratch = sm;
        std::vector<Read> reads;
        std::string args;
        const unsigned dst = pred.physical(i.destination);
        scalar_load(scratch,reads,args,i,dst);
        const auto& read = reads.front();
        require(read.prefix() && read.sgpr == base && read.offset+read.bytes <= end);
        for (unsigned n = 0; n < i.dataDwordCount; ++n) {
            pred.overwrite(dst+n,require);
            sm.invalidate(dst+n);
            const auto name = "p" + std::to_string(i.programCounter) + "_" + std::to_string(n);
            body += "    uint " + name + " = (" + pred.active_lanes() + ") ? eight" +
                    std::to_string(owner) + "[" + std::to_string(read.offset/4+n) + "] : 0u;\n";
            choices.waiting.push_back({dst+n,name});
        }
        return true;
    }

    void commit(unsigned pc, const Read& read, const PixelPredicates& pred,
                std::string& body, auto require) {
        if (!owner || pc != owner) return;
        require(!pred.guarded() && read.prefix() && read.sgpr == base && read.offset+read.bytes >= end);
        body = "    const device uint* eight" + std::to_string(pc) + " = b" +
               std::to_string(read.slot) + ";\n" + body;
        owner = 0;
    }
};
}
