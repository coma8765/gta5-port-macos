#pragma once

#include "archive_pixel_predicates.hpp"

namespace archive_graphics {
// VCC_HI starts at two. The signed comparison precedes both the
// increment and the first indexed issue. There is no single-item tail.
struct PixelSignedQuad264Empty {
    static bool valid(ScalarOffset::Term src, std::span<const Read> reads) {
        return src.op == ScalarOffset::loaded && !src.word && src.value < reads.size() &&
               reads[src.value].prefix() && reads[src.value].bytes == 4 && !reads[src.value].program;
    }

    static bool empty(ScalarOffset::Term src, std::span<const Read> reads,
                      std::span<const uint32_t> users,
                      std::span<const ps5::gpu::Snapshot> memory) {
        if (!valid(src,reads))
            throw ps5::gpu::Error{"invalid_scalar_predicate",src.value};
        const auto count = reads.subspan(src.value,1);
        const auto buffers = archive_graphics::bind(count,users,memory);
        return int32_t(resolve_word({{{ScalarOffset::loaded,0,0}}},count,buffers,users)) <= 2;
    }

    static std::optional<ScalarOffset::Term> skip(
            const ShaderRecompiler::RdnaProgram& program,
            const ShaderRecompiler::RdnaInstruction& branch, const PixelPredicates& pred,
            const ScalarMemory& sm, std::span<const Read> reads, const PixelRequest& request) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        using E = ScalarOffset;
        const unsigned pc = branch.programCounter, exit = branch.branchTarget;
        auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
        auto is = [&](unsigned p, O op, unsigned words = 1) {
            const auto* i = at(p);
            return i && i->op == op && i->wordCount == words && i->unsupportedReason.empty();
        };
        if (!request.linked || !request.verified_draw || request.memory.empty() ||
            pred.saved == pred.none || !pred.copies.empty() || sm.pending_words().any() ||
            pc < 8 || !is(pc-8,O::SWaitcnt) || at(pc-8)->rawWords[0] != 0xbf8cc07fu ||
            !is(pc-4,O::SCmpLtI32) || pred.scc != "p"+std::to_string(pc-4) ||
            !is(pc,O::SCbranchScc0) || exit <= pc+44 || !is(exit-4,O::SBranch) ||
            at(exit-4)->branchTarget != pc-8) return {};

        const auto& test = *at(pc-4);
        if (test.source0.kind != K::VccHi || sm.value(107) != E{{{E::literal,2}}} ||
            test.source1.kind != K::ScalarRegister || test.source1.reg >= 106) return {};
        const auto value = sm.value(test.source1.reg);
        if (value.terms.size() != 1) return {};
        const auto src = value.terms.front();
        if (!valid(src,reads)) return {};

        // trunc(i/2) is computed before i += 2. Never infer a bound
        // from that recurrence or publish any of the skipped definitions.
        unsigned p = pc+4;
        for (uint32_t word : {0x916a9f6bu,0x876a816au,0x816a6a6bu,
                              0x916a816au,0x816b826bu,0x936a906au}) {
            const auto* op = at(p);
            if (!op || op->wordCount != 1 || !op->unsupportedReason.empty() ||
                op->rawWords[0] != word) return {};
            p += 4;
        }
        const auto* quad = at(p);
        if (!is(p,O::SBufferLoadDwordx4,2) || quad->dataDwordCount != 4 ||
            quad->destination.kind != K::ScalarRegister || quad->source0.kind != K::ScalarRegister ||
            quad->source0.reg != reads[src.value].sgpr || !sm.direct(quad->source0.reg,4) ||
            quad->source1.kind != K::VccLo || quad->rawWords[1] != 0xd4000000u ||
            !is(p+8,O::SWaitcnt) || at(p+8)->rawWords[0] != 0xbf8cc07fu) return {};

        // Leave both packs, the exact EXEC restore and export to the
        // ordinary emitter. They must use only the preheader values.
        if (!is(exit,O::VCvtPkrtzF16F32) || !is(exit+4,O::VCvtPkrtzF16F32,2) ||
            !is(exit+12,O::SMovB64) || at(exit+12)->rawWords[0] != (0xbefe0400u | pred.saved) ||
            !is(exit+16,O::Exp,2) || !is(exit+24,O::SEndpgm) ||
            !empty(src,reads,request.users,request.memory)) return {};
        return src;
    }
};
}
