#pragma once

#include "archive_pixel_coverage.hpp"

namespace archive_graphics {
// PixelCoverage verifies both SCC0 edges, their common disabled export,
// the intervening vector-only definitions and both exact EXEC installs.
// A surviving lane cannot prove that any wave will issue the pair at bind
// time. Reuse only a prefix already owned before the first exit.
struct PixelDualSccPair {
    unsigned first{}, start{};

    void filter(const ShaderRecompiler::RdnaProgram& program,
                const ShaderRecompiler::RdnaInstruction& mask, const PixelCoverage& coverage) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const unsigned pc = mask.programCounter;
        const auto* cmp = pc >= 4 ? at(pc-4) : nullptr;
        if (!cmp || cmp->op != O::VCmpLtF32 || cmp->wordCount != 1 ||
            cmp->destination.kind != K::VccLo || mask.source1.kind != K::VccLo ||
            mask.destination.kind != K::ScalarRegister) return;
        if (!coverage.second_quad_filter) {
            if (mask.source0.kind == K::ExecLo && coverage.exact_start == pc+12)
                first = coverage.exact_start;
            return;
        }
        if (!first || !coverage.restored || pc < first+4 || mask.source0.kind != K::ScalarRegister ||
            mask.source0.reg != coverage.pair || pc+40 > coverage.empty) return;
        const auto* pair = at(pc+12);
        const auto* wait = at(pc+20);
        if (!pair || pair->op != O::SBufferLoadDwordx2 || pair->wordCount != 2 ||
            pair->family != RdnaInstructionFamily::SMEM || pair->dataDwordCount != 2 ||
            pair->destination.kind != K::VccLo || pair->source0.kind != K::ScalarRegister ||
            pair->source1.kind != K::Null || (pair->rawWords[1] >> 25) != 125 ||
            !wait || wait->op != O::SWaitcnt || wait->wordCount != 1 ||
            (wait->rawWords[0] & 0x3f00u)) return;
        // Each scalar half feeds one full-width lane-local multiply.
        // Normal SDWA and vector operand checks still apply.
        for (unsigned n : {0u,1u}) {
            const auto* mul = at(pc+24+8*n);
            if (!mul || mul->op != O::VMulF32 || mul->family != RdnaInstructionFamily::VOP2 ||
                mul->wordCount != 2 || (mul->rawWords[0] & 511u) != 249 ||
                mul->rawWords[1] != (0x1686266au + n) ||
                mul->source0.kind != (n ? K::VccHi : K::VccLo) ||
                mul->source1.kind != K::VectorRegister || mul->destination.kind != K::VectorRegister ||
                mul->source0.dpp || mul->source0.dpp8) return;
        }
        start = pc+12;
    }

    bool contains(unsigned pc, PixelPredicates& pred) {
        if (!start || pc < start) return false;
        if (pc == start || pc == start+8 || pc == start+12 || pc == start+20) return true;
        // Do not let conditional words become scalar facts in the suffix.
        pred.literals[106].clear();
        pred.literals[107].clear();
        start = 0;
        return false;
    }
};
}
