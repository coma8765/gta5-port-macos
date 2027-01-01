#pragma once

#include "archive_pixel_predicates.hpp"

namespace archive_graphics {
// The compare reads VCC_LO as data before the copy overwrites VCC.
// Retain its immutable load, never the contents of VCC at branch time.
struct PixelSavedVote {
    unsigned first, second, pair, load;
    std::string bit;
    static constexpr auto op = ScalarCompare::src_gt_zero;

    static std::optional<PixelSavedVote> match(const ShaderRecompiler::RdnaProgram& program,
            const ShaderRecompiler::RdnaInstruction& cmp, const ScalarMemory& sm,
            std::span<const Read> reads, const std::string& bit) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        const unsigned pair = cmp.destination.reg;
        if (cmp.op != O::VCmpGtF32 || cmp.destination.kind != K::ScalarRegister ||
            pair >= 105 || (pair & 1) || cmp.source0.kind != K::VccLo ||
            cmp.source1.kind != K::IntegerInlineConstant || cmp.source1.value ||
            cmp.wordCount != 2 || cmp.rawWords[0] != 0x7c0900f9u ||
            cmp.rawWords[1] != (0x8686806au | pair<<8)) return {};
        const auto word = sm.value(106);
        if (word.terms.size() != 1) return {};
        const auto src = word.terms.front();
        if (src.op != ScalarOffset::loaded || src.word || src.value >= reads.size() ||
            !predicate_source(reads[src.value],reads.first(src.value),op,0)) return {};

        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        auto vote = [&](const RdnaInstruction* i) {
            return i && i->op == O::SCbranchVccz && i->wordCount == 1 &&
                   (i->rawWords[0] & 0xffff8000u) == 0xbf860000u &&
                   i->branchTarget == i->programCounter+4+4*(i->rawWords[0]&0xffffu) &&
                   at(i->branchTarget);
        };
        // No control transfers, EXEC changes or alternate mask definitions.
        bool copied = false;
        unsigned pc = cmp.programCounter+8;
        for (; ; pc += 4) {
            const auto* i = at(pc);
            if (!i || i->wordCount != 1) return {};
            if (vote(i)) break;
            if (i->op == O::VInterpP1F32 || i->op == O::VInterpP2F32 ||
                (i->op == O::SMovB32 && (i->rawWords[0] >> 8) == 0xbefc03u) ||
                (i->op == O::SMovB64 && i->source0.kind == K::ExecLo &&
                 i->destination.kind == K::ScalarRegister)) continue;
            if (copied || i->op != O::SMovB64 || i->rawWords[0] != (0xbeea0400u | pair)) return {};
            copied = true;
        }
        if (!copied) return {};
        for (unsigned n = 1; n <= 4; ++n) {
            const auto* move = at(pc+4*n);
            if (!move || move->wordCount != 1 || move->op != O::VMovB32 ||
                move->destination.kind != K::VectorRegister) return {};
        }
        const auto* mask = at(pc+20);
        const auto* inner = at(pc+24);
        const auto* payload = at(pc+28);
        const auto* wait = at(pc+36);
        if (!mask || mask->op != O::SAndB64 || mask->wordCount != 1 ||
            mask->rawWords[0] != (0x87ea007eu | pair<<8) || !vote(inner) ||
            inner->branchTarget < pc+40 || inner->branchTarget >= at(pc)->branchTarget ||
            !payload || payload->op != O::SBufferLoadDwordx16 || payload->wordCount != 2 ||
            !wait || wait->rawWords[0] != 0xbf8cc07fu) return {};
        return PixelSavedVote{pc,pc+24,pair,src.value,bit};
    }

    bool select(std::span<Read> reads, const PixelRequest& request) const {
        const auto prior = reads.first(load+1);
        const auto buffers = archive_graphics::bind(prior,request.users,request.memory);
        const ScalarOffset word{{{ScalarOffset::loaded,load,0}}};
        const bool active = compare_scalar_f32(op,resolve_word(word,prior,buffers,request.users));
        reads[load].predicate = ScalarPredicate{op,0,active};
        return active;
    }
};
}
