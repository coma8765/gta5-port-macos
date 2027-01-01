#pragma once

#include "archive_pixel_predicates.hpp"

namespace archive_graphics {
// The paired loop and its single-element tail have different signed
// limits. Specialize only when both SCC0 edges are taken on entry.
struct PixelSignedQuad112 {
    ScalarOffset::Term source{};
    unsigned exit{}, terminal{};

    static bool empty(ScalarOffset::Term src, std::span<const Read> reads,
                      std::span<const uint32_t> users,
                      std::span<const ps5::gpu::Snapshot> memory) {
        if (src.op != ScalarOffset::loaded || src.word || src.value >= reads.size() ||
            !reads[src.value].prefix() || reads[src.value].bytes != 4 || reads[src.value].program)
            throw ps5::gpu::Error{"invalid_scalar_predicate",src.value};
        const auto count = reads.subspan(src.value,1);
        const auto buffers = archive_graphics::bind(count,users,memory);
        const uint32_t bits = resolve_word({{{ScalarOffset::loaded,0,0}}},count,buffers,users);
        // S_ADD_I32 wraps before the signed compare. INT_MIN enters
        // the loop, while one skips the loop but enters the tail.
        return int32_t(bits-1u) <= 0 && int32_t(bits) <= 0;
    }

    bool skip(const ShaderRecompiler::RdnaProgram& program,
              const ShaderRecompiler::RdnaInstruction& branch, const PixelPredicates& pred,
              const ScalarMemory& sm, std::span<const Read> reads, const PixelRequest& request) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        using E = ScalarOffset;
        const unsigned pc = branch.programCounter, tail = branch.branchTarget;
        auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
        auto one = [&](unsigned p, O op) {
            const auto* i = at(p);
            return i && i->wordCount == 1 && i->unsupportedReason.empty() && i->op == op;
        };
        if (!request.linked || !request.verified_draw || request.memory.empty() || pc < 20 ||
            !one(pc-4,O::SCmpLtI32) || pred.scc != "p"+std::to_string(pc-4) ||
            !one(pc,O::SCbranchScc0) || tail <= pc+40 || !one(tail-4,O::SBranch) ||
            at(tail-4)->branchTarget != pc-4 || !one(tail,O::SCmpLtI32) ||
            !one(tail+4,O::SCbranchScc0) || at(tail+4)->branchTarget <= tail+8 ||
            !at(at(tail+4)->branchTarget)) return false;
        const auto& test = *at(pc-4);
        const auto& last = *at(tail);
        if (test.source0.kind != K::ScalarRegister ||
            (test.source1.kind != K::VccHi && test.source1.kind != K::ScalarRegister) ||
            last.source0.kind != K::ScalarRegister || last.source0.reg != test.source0.reg ||
            last.source1.kind != K::ScalarRegister) return false;
        const unsigned seed = test.source0.reg, count = last.source1.reg;
        if (seed >= 106 || count >= 106 || sm.pending_words()[count] ||
            sm.value(seed) != E{{{E::literal,0}}}) return false;
        const auto value = sm.value(count);
        if (value.terms.size() != 1 || value.terms.front().op != E::loaded ||
            sm.value(pred.physical(test.source1)) != E::combine(E::add,value,{{{E::literal,~0u}}})) return false;
        source = value.terms.front();
        if (source.value >= reads.size() || source.word || !reads[source.value].prefix() ||
            reads[source.value].bytes != 4 || reads[source.value].program)
            return false;

        const unsigned base = reads[source.value].sgpr;
        if (test.source1.kind == K::ScalarRegister) {
            // No outstanding entry loads. Both skipped blocks form
            // VCC_HI = 16*i + bias and VCC_LO = 16*trunc(i/2), then
            // issue their own pair of reads before one common drain.
            auto block = [&](unsigned p, unsigned end, O high, O low) {
                if (end <= p || end-p <= 48) return false;
                for (uint32_t code : {0x916a9f00u | seed,0x936b9000u | seed,0x876a816au,
                                      0x816a6a00u | seed,0x916a816au}) {
                    const auto* op = at(p);
                    if (!op || op->wordCount != 1 || !op->unsupportedReason.empty() ||
                        op->rawWords[0] != code) return false;
                    p += 4;
                }
                auto indexed = [&](unsigned pos, O op, K offset, uint32_t encoding) {
                    const auto* load = at(pos);
                    return load && load->op == op && load->wordCount == 2 &&
                           load->unsupportedReason.empty() && load->source0.kind == K::ScalarRegister &&
                           load->source0.reg == base && load->source1.kind == offset &&
                           load->rawWords[1] == encoding;
                };
                return one(p,O::SAddI32) && (at(p)->rawWords[0] & 0xffff800fu) == 0xb7eb0000u &&
                       one(p+4,O::SMulI32) && at(p+4)->rawWords[0] == 0x936a906au &&
                       indexed(p+8,high,K::VccHi,0xd6000000u) &&
                       indexed(p+16,low,K::VccLo,0xd4000000u) &&
                       one(p+24,O::SWaitcnt) && at(p+24)->rawWords[0] == 0xbf8cc07fu;
            };
            const unsigned after = at(tail+4)->branchTarget;
            if (!sm.direct(base,4) || sm.pending_words().any() ||
                !block(pc+4,tail-4,O::SBufferLoadDwordx8,O::SBufferLoadDwordx4) ||
                !block(tail+8,after,O::SBufferLoadDwordx4,O::SBufferLoadDwordx2) ||
                !empty(source,reads,request.users,request.memory)) return false;
            // Resume normal translation, including any post-loop sample.
            exit = after;
            return true;
        }
        // Require the exact outstanding entry queue. The earlier count
        // was drained separately. Neither outstanding load defines it.
        const auto* pair = at(pc-20);
        const auto* four = at(pc-12);
        auto entry = [&](const RdnaInstruction* op, O kind, unsigned width) {
            return op && op->op == kind && op->wordCount == 2 && op->dataDwordCount == width &&
                   op->source0.kind == K::ScalarRegister && op->source0.reg == base &&
                   op->source1.kind == K::Null && op->destination.kind == K::ScalarRegister;
        };
        if (!entry(pair,O::SBufferLoadDwordx2,2) || !entry(four,O::SBufferLoadDwordx4,4) ||
            sm.pending_words() != ((std::bitset<108>(3) << pair->destination.reg) |
                                   (std::bitset<108>(15) << four->destination.reg))) return false;
        // The first index is trunc(seed/2)*16 + bias. Even though the
        // seed is zero, no indexed span is required on the two skips.
        const auto* quad = at(pc+28);
        if (!sm.direct(base,4) || !quad || quad->op != O::SBufferLoadDwordx4 ||
            quad->wordCount != 2 || quad->dataDwordCount != 4 || !quad->unsupportedReason.empty() ||
            quad->source0.kind != K::ScalarRegister || quad->source0.reg != base ||
            quad->source1.kind != K::VccLo || quad->rawWords[1] != 0xd4000000u ||
            !one(pc+36,O::SWaitcnt) || at(pc+36)->rawWords[0] != 0xbf8cc07fu) return false;
        unsigned p = pc+4;
        for (uint32_t code : {0x916a9f00u | seed,0x876a816au,0x816a6a00u | seed,
                              0x916a816au,0x936a906au}) {
            const auto* op = at(p);
            if (!op || op->wordCount != 1 || !op->unsupportedReason.empty() || op->rawWords[0] != code)
                return false;
            p += 4;
        }
        if (!one(p,O::SAddI32) || (at(p)->rawWords[0] & 0xffff00ffu) != 0x816a006au ||
            at(p)->source1.kind != K::IntegerInlineConstant || at(p)->source1.value % 16 ||
            at(p)->source1.value > 64 || !empty(source,reads,request.users,request.memory)) return false;

        exit = at(tail+4)->branchTarget;
        // A terminal pack/restore/export can leave the entry reads
        // outstanding. Keep their bindings and pending bits intact. No
        // skipped wait publishes them, even to the pack instructions.
        if (pred.saved != pred.none && one(exit,O::VCvtPkrtzF16F32) && one(exit+4,O::VCvtPkrtzF16F32) &&
            one(exit+8,O::SMovB64) && at(exit+8)->rawWords[0] == (0xbefe0400u | pred.saved) &&
            at(exit+12) && at(exit+12)->op == O::Exp && at(exit+12)->wordCount == 2 &&
            one(exit+20,O::SEndpgm)) terminal = exit+12;
        return true;
    }
};
}
